#define _POSIX_C_SOURCE 200809L

#include "cache.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

enum { HEADER_LIMIT = 8192, BUFFER_SIZE = 4096, IO_TIMEOUT = 15 };

struct target {
    char host[256];
    char port[6];
    char authority[264];
    char path[HEADER_LIMIT + 2];
};

static bool valid_port(const char *text)
{
    size_t length = strlen(text);
    if (length == 0 || length > 5 || strspn(text, "0123456789") != length)
        return false;

    long port = strtol(text, NULL, 10);
    return port > 0 && port <= 65535;
}

static void set_io_timeouts(int fd)
{
    struct timeval timeout = { .tv_sec = IO_TIMEOUT };
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
}

static ssize_t receive(int fd, void *buffer, size_t length)
{
    ssize_t count;
    do {
        count = recv(fd, buffer, length, 0);
    } while (count < 0 && errno == EINTR);
    return count;
}

static bool send_all(int fd, const void *buffer, size_t length)
{
    const char *next = buffer;
    while (length > 0) {
        ssize_t count = send(fd, next, length, 0);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return false;
        next += count;
        length -= (size_t)count;
    }
    return true;
}

static void send_error(int fd, const char *status)
{
    char response[256];
    int length = snprintf(response, sizeof(response),
                          "HTTP/1.0 %s\r\nConnection: close\r\n"
                          "Content-Length: 0\r\n\r\n", status);
    if (length > 0 && (size_t)length < sizeof(response))
        (void)send_all(fd, response, (size_t)length);
}

static const char *read_request(int fd, char request[HEADER_LIMIT + 1])
{
    size_t used = 0;
    while (used < HEADER_LIMIT) {
        ssize_t count = receive(fd, request + used, HEADER_LIMIT - used);
        if (count < 0)
            return (errno == EAGAIN || errno == EWOULDBLOCK)
                       ? "408 Request Timeout" : "400 Bad Request";
        if (count == 0)
            return "400 Bad Request";

        used += (size_t)count;
        if (memchr(request, '\0', used))
            return "400 Bad Request";
        request[used] = '\0';
        if (strstr(request, "\r\n\r\n"))
            return NULL;
    }
    return "431 Request Header Fields Too Large";
}

static bool parse_url(const char *url, struct target *target)
{
    if (strncmp(url, "http://", 7) != 0)
        return false;
    for (const unsigned char *p = (const unsigned char *)url; *p; ++p) {
        if (*p <= ' ' || *p == 127 || *p == '#')
            return false;
    }

    const char *authority = url + 7;
    const char *path = authority + strcspn(authority, "/?");
    size_t authority_length = (size_t)(path - authority);
    if (authority_length == 0 || authority_length >= sizeof(target->authority))
        return false;

    memcpy(target->authority, authority, authority_length);
    target->authority[authority_length] = '\0';

    const char *host = target->authority;
    const char *host_end;
    const char *suffix;
    const char *allowed = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789.-";
    if (*host == '[') {
        ++host;
        host_end = strchr(host, ']');
        if (!host_end)
            return false;
        suffix = host_end + 1;
        allowed = "0123456789abcdefABCDEF:.";
    } else {
        host_end = host + strcspn(host, ":");
        suffix = host_end;
    }

    size_t host_length = (size_t)(host_end - host);
    if (host_length == 0 || host_length >= sizeof(target->host)
        || strspn(host, allowed) != host_length)
        return false;

    const char *port = "80";
    if (*suffix != '\0') {
        if (*suffix != ':' || !valid_port(suffix + 1))
            return false;
        port = suffix + 1;
    }

    memcpy(target->host, host, host_length);
    target->host[host_length] = '\0';
    strcpy(target->port, port);
    snprintf(target->path, sizeof(target->path), "%s%s",
             *path == '/' ? "" : "/", path);
    return true;
}

static const char *parse_request(char *request, struct target *target)
{
    char *line_end = strstr(request, "\r\n");
    *line_end = '\0';
    char *url = strchr(request, ' ');
    if (!url)
        return "400 Bad Request";
    *url++ = '\0';

    char *version = strchr(url, ' ');
    if (!version)
        return "400 Bad Request";
    *version++ = '\0';
    if (strcmp(version, "HTTP/1.0") != 0 && strcmp(version, "HTTP/1.1") != 0)
        return "400 Bad Request";
    if (strcmp(request, "GET") != 0)
        return "501 Not Implemented";

    return parse_url(url, target) ? NULL : "400 Bad Request";
}

static int connect_origin(const struct target *target)
{
    struct addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM };
    struct addrinfo *addresses;
    if (getaddrinfo(target->host, target->port, &hints, &addresses) != 0)
        return -1;

    int fd = -1;
    for (struct addrinfo *address = addresses; address; address = address->ai_next) {
        fd = socket(address->ai_family, address->ai_socktype, address->ai_protocol);
        if (fd < 0)
            continue;
        set_io_timeouts(fd);
        if (connect(fd, address->ai_addr, address->ai_addrlen) == 0)
            break;
        close(fd);
        fd = -1;
    }

    freeaddrinfo(addresses);
    return fd;
}

struct response_info {
    bool has_length;
    size_t body_length;
    bool keep;
};

static bool parse_length(const char *begin, const char *end, size_t *length)
{
    size_t value = 0;
    for (const char *p = begin; p < end; ++p) {
        if (*p < '0' || *p > '9')
            return false;
        size_t digit = (size_t)(*p - '0');
        if (value > (CACHE_MAX_RESPONSE - digit) / 10)
            return false;
        value = value * 10 + digit;
    }

    if (begin == end)
        return false;
    *length = value;
    return true;
}

static bool header_is(const char *begin, const char *colon, const char *name)
{
    size_t length = (size_t)(colon - begin);
    return strlen(name) == length && strncasecmp(begin, name, length) == 0;
}

static bool prevents_reuse(const char *begin, const char *end)
{
    while (begin < end) {
        while (begin < end && (*begin == ' ' || *begin == '\t' || *begin == ','))
            ++begin;
        const char *name_end = begin;
        while (name_end < end && *name_end != '=' && *name_end != ','
               && *name_end != ' ' && *name_end != '\t')
            ++name_end;

        if (header_is(begin, name_end, "no-store")
            || header_is(begin, name_end, "no-cache")
            || header_is(begin, name_end, "private"))
            return true;

        while (begin < end && *begin != ',')
            ++begin;
    }
    return false;
}

static bool inspect_response(const char *headers, const char *header_stop,
                             struct response_info *info)
{
    const char *line_end = strstr(headers, "\r\n");
    if (line_end - headers < 12 || strncmp(headers, "HTTP/1.", 7) != 0
        || (headers[7] != '0' && headers[7] != '1') || headers[8] != ' '
        || strspn(headers + 9, "0123456789") != 3
        || (headers[12] != ' ' && headers + 12 != line_end))
        return false;

    int status = (int)strtol(headers + 9, NULL, 10);
    if (status < 200 || status > 599)
        return false;
    info->keep = status == 200;

    const char *line = line_end + 2;
    while (line < header_stop) {
        line_end = strstr(line, "\r\n");
        const char *colon = memchr(line, ':', (size_t)(line_end - line));
        if (!colon || colon == line)
            return false;

        const char *begin = colon + 1;
        const char *end = line_end;
        while (begin < end && (*begin == ' ' || *begin == '\t'))
            ++begin;
        while (end > begin && (end[-1] == ' ' || end[-1] == '\t'))
            --end;

        if (header_is(line, colon, "Content-Length")) {
            size_t length;
            if (!parse_length(begin, end, &length)
                || (info->has_length && length != info->body_length))
                return false;
            info->has_length = true;
            info->body_length = length;
        } else if (header_is(line, colon, "Transfer-Encoding")) {
            return false;
        } else if (header_is(line, colon, "Vary") || header_is(line, colon, "Set-Cookie")
                   || (header_is(line, colon, "Cache-Control") && prevents_reuse(begin, end))) {
            info->keep = false;
        }

        line = line_end + 2;
    }

    if (status == 204 || status == 304) {
        info->has_length = true;
        info->body_length = 0;
    }
    return true;
}

static bool download_response(int origin, struct cache_entry *entry)
{
    char headers[HEADER_LIMIT + 1];
    size_t used = 0;
    while (used < HEADER_LIMIT) {
        ssize_t count = receive(origin, headers + used, HEADER_LIMIT - used);
        if (count <= 0)
            return false;

        used += (size_t)count;
        headers[used] = '\0';
        const char *end = strstr(headers, "\r\n\r\n");
        if (!end)
            continue;

        size_t header_size = (size_t)(end + 4 - headers);
        struct response_info info = {0};
        if (!inspect_response(headers, end + 2, &info)
            || (info.has_length && info.body_length > CACHE_MAX_RESPONSE - header_size))
            return false;

        if (!info.keep)
            cache_stop_reuse(entry);

        size_t body_received = used - header_size;
        if (info.has_length && body_received > info.body_length)
            body_received = info.body_length;
        if (!cache_append(entry, headers, header_size + body_received))
            return false;

        char buffer[BUFFER_SIZE];
        while (!info.has_length || body_received < info.body_length) {
            size_t capacity = sizeof(buffer);
            if (info.has_length && info.body_length - body_received < capacity)
                capacity = info.body_length - body_received;

            count = receive(origin, buffer, capacity);
            if (count == 0 && !info.has_length)
                break;
            if (count <= 0 || !cache_append(entry, buffer, (size_t)count))
                return false;
            body_received += (size_t)count;
        }

        return true;
    }
    return false;
}

struct download_job {
    struct cache_entry *entry;
    struct target target;
};

static void *load_into_cache(void *argument)
{
    struct download_job *job = argument;
    int origin = connect_origin(&job->target);
    bool success = false;

    if (origin >= 0) {
        char request[HEADER_LIMIT + 512];
        int length = snprintf(request, sizeof(request),
                              "GET %s HTTP/1.0\r\nHost: %s\r\nConnection: close\r\n\r\n",
                              job->target.path, job->target.authority);
        if (length > 0 && (size_t)length < sizeof(request)
            && send_all(origin, request, (size_t)length))
            success = download_response(origin, job->entry);
        close(origin);
    }

    cache_finish(job->entry, success);
    free(job);
    return NULL;
}

static bool start_downloader(struct cache_entry *entry, const struct target *target)
{
    struct download_job *job = malloc(sizeof(*job));
    if (!job)
        return false;

    job->entry = entry;
    job->target = *target;

    pthread_t thread;
    if (pthread_create(&thread, NULL, load_into_cache, job) != 0) {
        free(job);
        return false;
    }
    pthread_detach(thread);
    return true;
}

static void serve_from_cache(int client, const struct target *target)
{
    char key[sizeof(target->authority) + sizeof(target->path)];
    snprintf(key, sizeof(key), "%s\n%s", target->authority, target->path);

    bool start_download;
    struct cache_entry *entry = cache_acquire(key, &start_download);
    if (!entry) {
        send_error(client, "503 Service Unavailable");
        return;
    }

    if (start_download && !start_downloader(entry, target))
        cache_finish(entry, false);

    size_t offset = 0;
    char buffer[BUFFER_SIZE];
    for (;;) {
        ssize_t count = cache_read(entry, offset, buffer, sizeof(buffer));
        if (count < 0 && offset == 0)
            send_error(client, "502 Bad Gateway");
        if (count <= 0 || !send_all(client, buffer, (size_t)count))
            break;
        offset += (size_t)count;
    }

    cache_release(entry);
}

static void *handle_client(void *argument)
{
    int client = *(int *)argument;
    free(argument);
    set_io_timeouts(client);

    char request[HEADER_LIMIT + 1];
    struct target target;
    const char *error = read_request(client, request);
    if (!error)
        error = parse_request(request, &target);

    if (error)
        send_error(client, error);
    else
        serve_from_cache(client, &target);

    close(client);
    return NULL;
}

static int listen_on_loopback(const char *port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;

    int reuse = 1;
    struct sockaddr_in address = {
        .sin_family = AF_INET,
        .sin_port = htons((unsigned short)strtol(port, NULL, 10)),
    };
    (void)inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) < 0
        || bind(fd, (struct sockaddr *)&address, sizeof(address)) < 0
        || listen(fd, SOMAXCONN) < 0) {
        int error = errno;
        close(fd);
        errno = error;
        return -1;
    }
    return fd;
}

int main(int argc, char **argv)
{
    const char *port = argc == 2 ? argv[1] : "80";
    if (argc > 2 || !valid_port(port)) {
        fprintf(stderr, "Usage: %s [port]\n", argv[0]);
        return EXIT_FAILURE;
    }

    if (signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
        perror("signal");
        return EXIT_FAILURE;
    }

    int listener = listen_on_loopback(port);
    if (listener < 0) {
        perror("listen socket");
        return EXIT_FAILURE;
    }
    fprintf(stderr, "Proxy listening on 127.0.0.1:%s\n", port);

    for (;;) {
        int client = accept(listener, NULL, NULL);
        if (client < 0) {
            if (errno == EINTR)
                continue;
            perror("accept");
            break;
        }

        int *argument = malloc(sizeof(*argument));
        if (!argument) {
            close(client);
            continue;
        }
        *argument = client;

        pthread_t thread;
        int error = pthread_create(&thread, NULL, handle_client, argument);
        if (error != 0) {
            fprintf(stderr, "pthread_create: %s\n", strerror(error));
            free(argument);
            close(client);
            continue;
        }
        pthread_detach(thread);
    }

    close(listener);
    return EXIT_FAILURE;
}
