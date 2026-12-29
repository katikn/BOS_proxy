#define _POSIX_C_SOURCE 200809L

#include "cache.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

enum { CACHE_MAX_ENTRIES = 16 };

enum cache_state { LOADING, READY, FAILED };

struct cache_entry {
    struct cache_entry *next;
    char *key;
    unsigned char *data;
    size_t size;
    size_t capacity;
    size_t readers;
    enum cache_state state;
    bool reusable;
    pthread_cond_t changed;
};

static pthread_mutex_t cache_lock = PTHREAD_MUTEX_INITIALIZER;
static struct cache_entry *entries;
static size_t entry_count;

static void remove_entry(struct cache_entry *entry)
{
    struct cache_entry **link = &entries;
    while (*link != entry)
        link = &(*link)->next;

    *link = entry->next;
    --entry_count;
    pthread_cond_destroy(&entry->changed);
    free(entry->data);
    free(entry->key);
    free(entry);
}

struct cache_entry *cache_acquire(const char *key, bool *start_download)
{
    *start_download = false;
    pthread_mutex_lock(&cache_lock);

    struct cache_entry *oldest_unused = NULL;
    for (struct cache_entry *entry = entries; entry; entry = entry->next) {
        if (entry->reusable && strcmp(entry->key, key) == 0) {
            ++entry->readers;
            pthread_mutex_unlock(&cache_lock);
            return entry;
        }

        if (entry->state != LOADING && entry->readers == 0)
            oldest_unused = entry;
    }

    if (entry_count == CACHE_MAX_ENTRIES && !oldest_unused) {
        pthread_mutex_unlock(&cache_lock);
        return NULL;
    }

    struct cache_entry *entry = calloc(1, sizeof(*entry));
    if (!entry) {
        pthread_mutex_unlock(&cache_lock);
        return NULL;
    }

    entry->key = strdup(key);
    if (!entry->key || pthread_cond_init(&entry->changed, NULL) != 0) {
        free(entry->key);
        free(entry);
        pthread_mutex_unlock(&cache_lock);
        return NULL;
    }

    if (entry_count == CACHE_MAX_ENTRIES)
        remove_entry(oldest_unused);

    entry->readers = 1;
    entry->state = LOADING;
    entry->reusable = true;
    entry->next = entries;
    entries = entry;
    ++entry_count;
    *start_download = true;

    pthread_mutex_unlock(&cache_lock);
    return entry;
}

void cache_release(struct cache_entry *entry)
{
    pthread_mutex_lock(&cache_lock);
    --entry->readers;
    if (entry->readers == 0 && entry->state != LOADING && !entry->reusable)
        remove_entry(entry);
    pthread_mutex_unlock(&cache_lock);
}

bool cache_append(struct cache_entry *entry, const void *data, size_t count)
{
    if (count == 0)
        return true;

    pthread_mutex_lock(&cache_lock);
    if (count > CACHE_MAX_RESPONSE - entry->size) {
        pthread_mutex_unlock(&cache_lock);
        return false;
    }

    size_t required = entry->size + count;
    if (required > entry->capacity) {
        size_t capacity = entry->capacity ? 2 * entry->capacity : 4096;
        if (capacity < required)
            capacity = required;
        if (capacity > CACHE_MAX_RESPONSE)
            capacity = CACHE_MAX_RESPONSE;

        unsigned char *buffer = realloc(entry->data, capacity);
        if (!buffer) {
            pthread_mutex_unlock(&cache_lock);
            return false;
        }
        entry->data = buffer;
        entry->capacity = capacity;
    }

    memcpy(entry->data + entry->size, data, count);
    entry->size = required;
    pthread_cond_broadcast(&entry->changed);
    pthread_mutex_unlock(&cache_lock);
    return true;
}

void cache_stop_reuse(struct cache_entry *entry)
{
    pthread_mutex_lock(&cache_lock);
    entry->reusable = false;
    pthread_mutex_unlock(&cache_lock);
}

void cache_finish(struct cache_entry *entry, bool success)
{
    pthread_mutex_lock(&cache_lock);
    entry->state = success ? READY : FAILED;
    if (!success)
        entry->reusable = false;
    pthread_cond_broadcast(&entry->changed);
    if (entry->readers == 0 && !entry->reusable)
        remove_entry(entry);
    pthread_mutex_unlock(&cache_lock);
}

ssize_t cache_read(struct cache_entry *entry, size_t offset, void *buffer, size_t capacity)
{
    pthread_mutex_lock(&cache_lock);
    while (offset == entry->size && entry->state == LOADING)
        pthread_cond_wait(&entry->changed, &cache_lock);

    if (entry->state == FAILED) {
        pthread_mutex_unlock(&cache_lock);
        return -1;
    }

    size_t count = entry->size - offset;
    if (count > capacity)
        count = capacity;
    if (count > 0)
        memcpy(buffer, entry->data + offset, count);

    pthread_mutex_unlock(&cache_lock);
    return (ssize_t)count;
}
