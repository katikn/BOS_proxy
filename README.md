```bash
# запуск
cc -std=c11 -Wall -Wextra -Wpedantic -pthread proxy.c cache.c -o proxy
./proxy 8080
```

```bash
# тестовый сервер
python3 demo_origin.py
```

```bash
# как работает
curl -fsSN --http1.0 --noproxy "" -x http://127.0.0.1:8080 http://127.0.0.1:9000/stream &
first_client=$!
sleep 1
curl -fsSN --http1.0 --noproxy "" -x http://127.0.0.1:8080 http://127.0.0.1:9000/stream
wait "$first_client"
```

```bash
# можно остановить работу сервера и проверить кэш
curl -fsSN --http1.0 --noproxy "" -x http://127.0.0.1:8080 http://127.0.0.1:9000/stream
```
