import os
import socket
import socketserver
import struct
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

HOST = '127.0.0.1'
END = b'\r\n\r\n'
HEADER = b'HTTP/1.0 200 OK\r\nContent-Length: 5' + END
OK = HEADER + b'hello'
hits = {}
resume = threading.Event()


def reset(s):
    s.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack('ii', 1, 0))
    s.close()


class Origin(socketserver.BaseRequestHandler):
    def handle(self):
        s = self.request
        s.settimeout(5)
        request = b''
        while END not in request:
            chunk = s.recv(4096)
            if not chunk:
                return
            request += chunk
        path = request.split()[1]
        hits[path] = hits.get(path, 0) + 1
        if hits[path] > 1:
            s.sendall(OK)
        elif path == b'/client':
            s.sendall(HEADER + b'h')
            if resume.wait(6):
                s.sendall(b'ello')
        elif path == b'/reset':
            reset(s)
        elif path == b'/short':
            s.sendall(HEADER + b'he')
            time.sleep(.3)
        elif path == b'/stall':
            time.sleep(19)
        elif path == b'/slow':
            s.sendall(HEADER + b'h')
            for byte in b'ello':
                time.sleep(4)
                s.sendall(bytes([byte]))
        else:
            s.sendall(OK)


def request(path):
    s = socket.create_connection((HOST, port), timeout=3)
    s.settimeout(23)
    s.sendall(b'GET http://' + authority + path + b' HTTP/1.0\r\nHost: ' + authority + END)
    return s


def read(s, n=None):
    data = b''
    while n is None or len(data) < n:
        chunk = s.recv(4096 if n is None else n - len(data))
        if not chunk:
            break
        data += chunk
    return data


def check(condition, message):
    if not condition:
        raise AssertionError(message)
    print('PASS', message, flush=True)


def retry(path):
    with request(path) as s:
        check(read(s) == OK and hits[path] == 2, f'{path!r} fresh retry')


def tests():
    with request(b'/client') as first:
        check(read(first, len(HEADER)+1) == HEADER+b'h', 'stream before completion')
        reset(first)
    with request(b'/client') as second:
        prefix = read(second, len(HEADER)+1)
        resume.set()
        check(prefix+read(second) == OK and hits[b'/client'] == 1, 'client RST, shared download')
    with request(b'/client') as s:
        check(read(s) == OK and hits[b'/client'] == 1, 'cache hit')
    with request(b'/reset') as s:
        check(read(s).startswith(b'HTTP/1.0 502 '), 'origin RST before headers')
    retry(b'/reset')
    with request(b'/short') as s:
        check(read(s) == HEADER+b'he', 'premature EOF after partial body')
    retry(b'/short')
    start = time.monotonic()
    with request(b'/stall') as stalled, request(b'/slow') as slow:
        data = read(stalled)
        elapsed = time.monotonic()-start
        check(data.startswith(b'HTTP/1.0 502 ') and 14 <= elapsed < 19,
              f'origin idle timeout ({elapsed:.2f}s)')
        check(read(slow) == OK and time.monotonic()-start > 15, 'continuous 16s transfer')
    retry(b'/stall')
    for i in range(20):
        with request(f'/item{i}'.encode()) as s:
            if read(s) != OK:
                raise AssertionError(i)
    with request(b'/client') as s:
        check(read(s) == OK and hits[b'/client'] == 2, 'cache eviction')


WRAPPER = """
#define _POSIX_C_SOURCE 200809L
#include <sys/socket.h>
int test_accept(int, struct sockaddr *, socklen_t *);
#define accept test_accept
#include "proxy.c"
#undef accept
int test_accept(int fd, struct sockaddr *addr, socklen_t *len) {
    int client = accept(fd, addr, len);
    if (client >= 0 && access("finished", F_OK) == 0) {
        close(client);
        close(fd);
        exit(0);
    }
    return client;
}
"""


def main():
    global port, authority
    root = Path(__file__).resolve().parent
    with tempfile.TemporaryDirectory() as tmp, socketserver.ThreadingTCPServer((HOST, 0), Origin) as server:
        authority = f'{HOST}:{server.server_address[1]}'.encode()
        threading.Thread(target=server.serve_forever, daemon=True).start()
        with socket.socket() as probe:
            probe.bind((HOST, 0))
            port = probe.getsockname()[1]
        Path(tmp, 'runner.c').write_text(WRAPPER)
        flags = ['-std=c11', '-g', '-O1', '-Wall', '-Wextra', '-pthread',
                 '-fsanitize=address,undefined', '-fno-omit-frame-pointer']
        env = dict(os.environ, UBSAN_OPTIONS='halt_on_error=1')
        if sys.platform.startswith('linux'):
            flags.append('-no-pie')
            env['ASAN_OPTIONS'] = 'detect_leaks=1:halt_on_error=1'
            if '--no-leaks' in sys.argv:
                print('Leak check disabled, ASan and UBSan active')
                env['ASAN_OPTIONS'] = 'detect_leaks=0:halt_on_error=1'
        else:
            print('ASan + UBSan only. Run on Linux for leak checks.')
        subprocess.run([os.getenv('CC','cc'), *flags, '-I', str(root),
                        'runner.c', str(root/'cache.c'), '-o', 'runner'], cwd=tmp, check=True)
        with subprocess.Popen(['./runner', str(port)], cwd=tmp, env=env) as proc:
            try:
                for _ in range(100):
                    if proc.poll() is not None:
                        raise RuntimeError('proxy exited during startup')
                    try:
                        socket.create_connection((HOST, port), timeout=1).close()
                        break
                    except ConnectionRefusedError:
                        time.sleep(.03)
                tests()
                server.shutdown()
                time.sleep(.5)
                Path(tmp, 'finished').touch()
                socket.create_connection((HOST, port), timeout=1).close()
                check(proc.wait(timeout=10) == 0, 'clean sanitizer exit')
            finally:
                resume.set()
                if proc.poll() is None:
                    proc.kill()


if __name__ == '__main__':
    main()
