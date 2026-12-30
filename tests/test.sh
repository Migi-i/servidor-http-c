#!/usr/bin/env bash
# Testes de integração: sobe o servidor, faz requisições com curl
# (e algumas cruas, via python3) e valida status, conteúdo, MIME,
# traversal, framing, keep-alive e encerramento.
set -u

cd "$(dirname "$0")/.."

PORT="${TEST_PORT:-18080}"
BASE="http://127.0.0.1:${PORT}"
LOG_FILE="$(mktemp)"
FAILURES=0

./build/servidor --port "$PORT" --root www >"$LOG_FILE" 2>&1 &
SERVER_PID=$!

cleanup() {
  rm -f www/.env.teste www/atalho-teste.txt
  kill "$SERVER_PID" 2>/dev/null
  wait "$SERVER_PID" 2>/dev/null
  rm -f "$LOG_FILE"
}
trap cleanup EXIT

# Espera o servidor aceitar conexões.
for _ in $(seq 1 50); do
  if curl -s -o /dev/null "$BASE/"; then
    break
  fi
  sleep 0.1
done

check() {
  local name="$1"
  local expected="$2"
  local actual="$3"
  if [ "$expected" = "$actual" ]; then
    echo "ok   - $name"
  else
    echo "FALHA - $name (esperado: $expected, obtido: $actual)"
    FAILURES=$((FAILURES + 1))
  fi
}

check_contains() {
  local name="$1"
  local needle="$2"
  local haystack="$3"
  if printf '%s' "$haystack" | grep -qF "$needle"; then
    echo "ok   - $name"
  else
    echo "FALHA - $name (não encontrou: $needle)"
    FAILURES=$((FAILURES + 1))
  fi
}

# 1. Pagina inicial
STATUS=$(curl -s -o /tmp/corpo.html -w '%{http_code}' "$BASE/")
check "GET / retorna 200" "200" "$STATUS"
check_contains "GET / serve o index.html" "Servidor HTTP/1.1 em C" "$(cat /tmp/corpo.html)"

# 2. Tipo MIME do CSS
TYPE=$(curl -s -o /dev/null -w '%{content_type}' "$BASE/style.css")
check "GET /style.css tem MIME de CSS" "text/css; charset=utf-8" "$TYPE"

# 3. Tipo MIME do JSON
TYPE=$(curl -s -o /dev/null -w '%{content_type}' "$BASE/dados.json")
check "GET /dados.json tem MIME de JSON" "application/json; charset=utf-8" "$TYPE"

# 4. HEAD sem corpo, mas com Content-Length
HEADERS=$(curl -s -I "$BASE/")
check_contains "HEAD / retorna 200" "200 OK" "$HEADERS"
check_contains "HEAD / informa Content-Length" "Content-Length:" "$HEADERS"

# 5. Arquivo inexistente
STATUS=$(curl -s -o /dev/null -w '%{http_code}' "$BASE/nao-existe.html")
check "GET inexistente retorna 404" "404" "$STATUS"

# 6. Path traversal simples
STATUS=$(curl -s --path-as-is -o /dev/null -w '%{http_code}' "$BASE/../Makefile")
check "Traversal /../Makefile e bloqueado" "403" "$STATUS"

# 7. Path traversal codificado
STATUS=$(curl -s --path-as-is -o /dev/null -w '%{http_code}' "$BASE/%2e%2e/Makefile")
check "Traversal codificado e bloqueado" "403" "$STATUS"

# 8. Método não suportado fora da API
STATUS=$(curl -s -X POST -o /dev/null -w '%{http_code}' "$BASE/")
check "POST fora da API retorna 405" "405" "$STATUS"

# 8b. API: status
BODY=$(curl -s "$BASE/api/status")
check_contains "GET /api/status responde ok" '"status":"ok"' "$BODY"

# 8c. API: POST com corpo (echo)
BODY=$(curl -s -X POST -H 'Content-Type: text/plain' --data 'ola rococo' "$BASE/api/echo")
check_contains "POST /api/echo devolve o conteudo" '"conteudo":"ola rococo"' "$BODY"
check_contains "POST /api/echo conta os bytes" '"bytes":10' "$BODY"

# 8d. API: echo com aspas escapadas em JSON
BODY=$(curl -s -X POST --data 'disse "oi"' "$BASE/api/echo")
check_contains "POST /api/echo escapa aspas" 'disse \"oi\"' "$BODY"

# 8e. API: rota desconhecida e método errado
STATUS=$(curl -s -o /dev/null -w '%{http_code}' "$BASE/api/nada")
check "GET /api/nada retorna 404" "404" "$STATUS"
STATUS=$(curl -s -o /dev/null -w '%{http_code}' "$BASE/api/echo")
check "GET /api/echo retorna 405" "405" "$STATUS"

# 8f. Corpo grande demais retorna 413
STATUS=$(head -c 70000 /dev/zero | tr '\0' 'a' | curl -s -X POST --data-binary @- -o /dev/null -w '%{http_code}' "$BASE/api/echo")
check "POST com corpo gigante retorna 413" "413" "$STATUS"

# 8g. ETag presente e If-None-Match retorna 304 sem corpo
HEADERS=$(curl -s -D - -o /dev/null "$BASE/style.css")
check_contains "GET /style.css informa ETag" "ETag:" "$HEADERS"
ETAG=$(printf '%s' "$HEADERS" | grep -i '^ETag:' | tr -d '\r' | cut -d' ' -f2)
read -r STATUS SIZE_DOWN <<< "$(curl -s -H "If-None-Match: $ETAG" -o /dev/null -w '%{http_code} %{size_download}' "$BASE/style.css")"
check "If-None-Match igual retorna 304" "304" "$STATUS"
check "304 vem sem corpo" "0" "$SIZE_DOWN"
STATUS=$(curl -s -H 'If-None-Match: "etag-velha"' -o /dev/null -w '%{http_code}' "$BASE/style.css")
check "If-None-Match diferente retorna 200" "200" "$STATUS"

# 8h. Gzip para texto quando o cliente aceita
HEADERS=$(curl -s -H 'Accept-Encoding: gzip' -D - -o /tmp/corpo.gz "$BASE/style.css")
check_contains "Accept-Encoding gzip recebe Content-Encoding" "Content-Encoding: gzip" "$HEADERS"
check "Corpo gzip descomprime igual ao original" "$(cat www/style.css)" "$(gzip -dc /tmp/corpo.gz)"
HEADERS=$(curl -s -D - -o /dev/null "$BASE/style.css")
case "$HEADERS" in *"Content-Encoding"*) GZIP_SEM_PEDIR="sim";; *) GZIP_SEM_PEDIR="nao";; esac
check "Sem Accept-Encoding não comprime" "nao" "$GZIP_SEM_PEDIR"

# 9. Keep-alive: duas requisições na mesma conexão do curl
OUTPUT=$(curl -s -v "$BASE/" "$BASE/sobre.html" 2>&1)
check_contains "Keep-alive reutiliza a conexão" "Re-using existing connection" "$OUTPUT"

# 10. Query string não quebra a resolução do arquivo
STATUS=$(curl -s -o /dev/null -w '%{http_code}' "$BASE/style.css?v=2")
check "Query string e ignorada no caminho" "200" "$STATUS"

# 11. Concorrência: 20 requisições em paralelo, todas 200
rm -f /tmp/paralelo.txt
PIDS=""
for _ in $(seq 1 20); do
  ( curl -s -o /dev/null -w '%{http_code}\n' "$BASE/" >> /tmp/paralelo.txt ) &
  PIDS="$PIDS $!"
done
wait $PIDS
PARALLEL_OK=$(grep -c '^200$' /tmp/paralelo.txt || true)
rm -f /tmp/paralelo.txt
check "20 requisições em paralelo retornam 200" "20" "$PARALLEL_OK"

# 12. Correções de segurança e framing
HEADERS=$(curl -s -D - -o /dev/null "$BASE/")
check_contains "Resposta traz X-Content-Type-Options" "X-Content-Type-Options: nosniff" "$HEADERS"
check_contains "Resposta traz Content-Security-Policy" "Content-Security-Policy:" "$HEADERS"

# Arquivos ocultos nunca são servidos, nem por link simbólico.
printf 'SEGREDO=nao-servir\n' > www/.env.teste
ln -sf .env.teste www/atalho-teste.txt
STATUS=$(curl -s -o /tmp/corpo.html -w '%{http_code}' "$BASE/.env.teste")
check "GET /.env.teste retorna 404" "404" "$STATUS"
case "$(cat /tmp/corpo.html)" in *nao-servir*) VAZOU="sim";; *) VAZOU="nao";; esac
check "Conteúdo do arquivo oculto não vaza" "nao" "$VAZOU"
STATUS=$(curl -s -o /dev/null -w '%{http_code}' "$BASE/atalho-teste.txt")
check "Link para arquivo oculto retorna 404" "404" "$STATUS"
rm -f www/.env.teste www/atalho-teste.txt

# HEAD nunca tem corpo, nem em erro nem na API. A prova é crua:
# depois dos cabeçalhos do HEAD, um GET na mesma conexão tem que
# responder limpo (se viesse corpo, ele dessincronizaria o GET).
head_sem_corpo() {
  python3 - "$PORT" "$1" <<'PYEOF'
import socket, sys
sock = socket.create_connection(("127.0.0.1", int(sys.argv[1])), timeout=5)
sock.sendall(("HEAD %s HTTP/1.1\r\nHost: x\r\n\r\n" % sys.argv[2]).encode())
data = b""
while b"\r\n\r\n" not in data:
    chunk = sock.recv(4096)
    if not chunk:
        break
    data += chunk
status = data.split(b" ")[1].decode()
sock.sendall(b"GET /api/status HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
rest = b""
while True:
    chunk = sock.recv(4096)
    if not chunk:
        break
    rest += chunk
print(status, "sincronizado" if b'"status":"ok"' in rest else "dessincronizado")
PYEOF
}
check "HEAD /api/status retorna 405 sem corpo" "405 sincronizado" "$(head_sem_corpo /api/status)"
check "HEAD inexistente retorna 404 sem corpo" "404 sincronizado" "$(head_sem_corpo /nao-existe.html)"
check "HEAD / retorna 200 sem corpo" "200 sincronizado" "$(head_sem_corpo /)"

# URI longa demais é 414, não 400.
LONG_PATH=$(printf 'a%.0s' $(seq 1 2200))
STATUS=$(curl -s -o /dev/null -w '%{http_code}' "$BASE/$LONG_PATH")
check "URI longa retorna 414" "414" "$STATUS"

# Gzip que não compensa não pode anunciar Content-Encoding nem ETag -gz.
HEADERS=$(curl -s -H 'Accept-Encoding: gzip' -D - -o /dev/null "$BASE/dados.json")
case "$HEADERS" in *"Content-Encoding"*) GZIP_PEQUENO="sim";; *) GZIP_PEQUENO="nao";; esac
check "Arquivo pequeno sem gzip não anuncia Content-Encoding" "nao" "$GZIP_PEQUENO"
case "$HEADERS" in *"-gz"*) ETAG_GZ="sim";; *) ETAG_GZ="nao";; esac
check "ETag sem gzip não tem sufixo -gz" "nao" "$ETAG_GZ"
HEADERS=$(curl -s -H 'Accept-Encoding: xgzip' -D - -o /dev/null "$BASE/style.css")
case "$HEADERS" in *"Content-Encoding"*) GZIP_SUB="sim";; *) GZIP_SUB="nao";; esac
check "Accept-Encoding: xgzip não comprime" "nao" "$GZIP_SUB"

# Expect: 100-continue recebe o 100 e o echo funciona.
BODY=$(curl -s -H 'Expect: 100-continue' -X POST --data 'continuando' "$BASE/api/echo")
check_contains "POST com Expect: 100-continue funciona" '"conteudo":"continuando"' "$BODY"

# Requisições cruas que o curl não monta: framing inválido vira 400
# (ou 501 para chunked) e a conexão fecha, sem dessincronizar.
raw_status() {
  python3 - "$PORT" "$1" <<'PYEOF'
import os, socket, sys
sock = socket.create_connection(("127.0.0.1", int(sys.argv[1])), timeout=5)
sock.sendall(os.fsencode(sys.argv[2]))
data = b""
try:
    while b"\r\n\r\n" not in data:
        chunk = sock.recv(4096)
        if not chunk:
            break
        data += chunk
except socket.timeout:
    pass
print(data.split(b" ")[1].decode() if b" " in data else "sem-resposta")
PYEOF
}
STATUS=$(raw_status $'POST /api/echo HTTP/1.1\r\nContent-Length: 3\r\nContent-Length: 3\r\n\r\nabc')
check "Content-Length duplicado retorna 400" "400" "$STATUS"
STATUS=$(raw_status $'POST /api/echo HTTP/1.1\r\nContent-Length: -1\r\n\r\n')
check "Content-Length negativo retorna 400" "400" "$STATUS"
STATUS=$(raw_status $'POST /api/echo HTTP/1.1\r\nContent-Length: 3x\r\n\r\nabc')
check "Content-Length com lixo retorna 400" "400" "$STATUS"
STATUS=$(raw_status $'GET / HTTP/1.1\nHost: x\n\n')
check "Cabeçalhos só com LF retornam 400" "400" "$STATUS"
STATUS=$(raw_status $'POST /api/echo HTTP/1.1\r\nTransfer-Encoding: chunked\r\nContent-Length: 3\r\n\r\n')
check "Chunked com Content-Length retorna 400" "400" "$STATUS"
STATUS=$(raw_status $'POST /api/echo HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n0\r\n\r\n')
check "Chunked sem Content-Length retorna 501" "501" "$STATUS"
# Limite de cabeçalho é 431, não 400: valor gigante (mas bloco
# inteiro abaixo do teto de leitura) e cabeçalhos demais.
BIG_VALUE=$(printf 'a%.0s' $(seq 1 1100))
STATUS=$(raw_status "GET / HTTP/1.1"$'\r\n'"X-Grande: $BIG_VALUE"$'\r\n\r\n')
check "Valor de cabeçalho gigante retorna 431" "431" "$STATUS"
MANY_HEADERS="GET / HTTP/1.1"
for _ in $(seq 1 101); do MANY_HEADERS+=$'\r\n'"X-A: 1"; done
MANY_HEADERS+=$'\r\n\r\n'
STATUS=$(raw_status "$MANY_HEADERS")
check "Cabeçalhos demais retorna 431" "431" "$STATUS"

# Log sanitizado: aspas no alvo viram \x22, sem forjar a linha.
curl -s --path-as-is -o /dev/null "$BASE/a\"b" || true
sleep 0.2
if grep -qF 'a\x22b' "$LOG_FILE"; then LOG_OK="sim"; else LOG_OK="nao"; fi
check "Log escapa aspas do alvo" "sim" "$LOG_OK"

# Loopback também em IPv6, quando a máquina tem IPv6.
if python3 -c 'import socket; s=socket.socket(socket.AF_INET6); s.bind(("::1",0))' 2>/dev/null; then
  STATUS=$(curl -sg -o /dev/null -w '%{http_code}' "http://[::1]:${PORT}/")
  check "GET via IPv6 ::1 retorna 200" "200" "$STATUS"
fi

# 13. Encerramento rápido mesmo com conexão keep-alive ociosa aberta.
IDLE_PORT=$((PORT + 2))
./build/servidor --port "$IDLE_PORT" --root www >>"$LOG_FILE" 2>&1 &
IDLE_PID=$!
for _ in $(seq 1 50); do
  if curl -s -o /dev/null "http://127.0.0.1:${IDLE_PORT}/"; then break; fi
  sleep 0.1
done
python3 - "$IDLE_PORT" <<'PYEOF' &
import socket, sys, time
sock = socket.create_connection(("127.0.0.1", int(sys.argv[1])), timeout=5)
sock.sendall(b"GET / HTTP/1.1\r\nHost: x\r\n\r\n")
sock.recv(65536)
time.sleep(10)  # segura a conexão ociosa aberta
PYEOF
HOLDER_PID=$!
sleep 0.5
kill "$IDLE_PID" 2>/dev/null
EXITED="nao"
for _ in $(seq 1 30); do
  if ! kill -0 "$IDLE_PID" 2>/dev/null; then EXITED="sim"; break; fi
  sleep 0.1
done
check "Encerramento não espera a conexão ociosa" "sim" "$EXITED"
kill "$HOLDER_PID" 2>/dev/null
wait "$IDLE_PID" 2>/dev/null
wait "$HOLDER_PID" 2>/dev/null

# 14. HTTPS com certificado autoassinado gerado na hora
if command -v openssl >/dev/null 2>&1; then
  TLS_DIR=$(mktemp -d)
  openssl req -x509 -newkey rsa:2048 -nodes -days 1 \
    -keyout "$TLS_DIR/chave.pem" -out "$TLS_DIR/cert.pem" \
    -subj "/CN=localhost" >/dev/null 2>&1
  TLS_PORT=$((PORT + 1))
  ./build/servidor --port "$TLS_PORT" --root www \
    --tls-cert "$TLS_DIR/cert.pem" --tls-key "$TLS_DIR/chave.pem" \
    >>"$LOG_FILE" 2>&1 &
  TLS_PID=$!
  for _ in $(seq 1 50); do
    if curl -sk -o /dev/null "https://127.0.0.1:${TLS_PORT}/"; then break; fi
    sleep 0.1
  done
  STATUS=$(curl -sk -o /tmp/corpo-tls.html -w '%{http_code}' "https://127.0.0.1:${TLS_PORT}/")
  check "HTTPS GET / retorna 200" "200" "$STATUS"
  check_contains "HTTPS serve o index.html" "Servidor HTTP/1.1 em C" "$(cat /tmp/corpo-tls.html)"
  BODY=$(curl -sk -X POST --data 'segredo' "https://127.0.0.1:${TLS_PORT}/api/echo")
  check_contains "HTTPS POST /api/echo funciona" '"conteudo":"segredo"' "$BODY"
  HEADERS=$(curl -sk -D - -o /dev/null "https://127.0.0.1:${TLS_PORT}/")
  check_contains "HTTPS traz Strict-Transport-Security" "Strict-Transport-Security:" "$HEADERS"

  # Handshake com prazo absoluto: pingar um byte por vez num
  # registro TLS incompleto não renova a espera; o servidor fecha
  # perto dos 5 s do prazo, mesmo recebendo bytes o tempo todo.
  TRICKLE=$(python3 - "$TLS_PORT" <<'PYEOF'
import socket, sys, time
sock = socket.create_connection(("127.0.0.1", int(sys.argv[1])), timeout=5)
sock.settimeout(0.2)
start = time.monotonic()
# Cabeçalho de registro TLS anunciando 512 bytes que nunca chegam.
sock.sendall(b"\x16\x03\x01\x02\x00")
closed_at = None
while time.monotonic() - start < 9:
    try:
        sock.sendall(b"\x00")
    except OSError:
        closed_at = time.monotonic() - start
        break
    try:
        if sock.recv(4096) == b"":
            closed_at = time.monotonic() - start
            break
    except socket.timeout:
        pass
    except OSError:
        closed_at = time.monotonic() - start
        break
    time.sleep(0.5)
print("fechou-no-prazo" if closed_at is not None and 3.5 < closed_at < 7.5
      else "nao-fechou-no-prazo")
PYEOF
)
  check "Handshake TLS pingando bytes fecha no prazo absoluto" "fechou-no-prazo" "$TRICKLE"

  # Cadeia de certificados: folha + intermediária no mesmo PEM, com
  # verificação de verdade contra a raiz (sem a intermediária, o
  # curl recusaria). Só roda se a geração da cadeia funcionar.
  CHAIN_PORT=$((PORT + 3))
  if openssl req -x509 -newkey rsa:2048 -nodes -days 1 \
       -keyout "$TLS_DIR/raiz.key" -out "$TLS_DIR/raiz.pem" \
       -subj "/CN=Raiz Teste" \
       -addext "basicConstraints=critical,CA:TRUE" >/dev/null 2>&1 && \
     openssl req -newkey rsa:2048 -nodes \
       -keyout "$TLS_DIR/inter.key" -out "$TLS_DIR/inter.csr" \
       -subj "/CN=Intermediaria Teste" >/dev/null 2>&1 && \
     printf 'basicConstraints=critical,CA:TRUE,pathlen:0\n' > "$TLS_DIR/inter.ext" && \
     openssl x509 -req -in "$TLS_DIR/inter.csr" -CA "$TLS_DIR/raiz.pem" \
       -CAkey "$TLS_DIR/raiz.key" -CAcreateserial -days 1 \
       -out "$TLS_DIR/inter.pem" -extfile "$TLS_DIR/inter.ext" >/dev/null 2>&1 && \
     openssl req -newkey rsa:2048 -nodes \
       -keyout "$TLS_DIR/folha.key" -out "$TLS_DIR/folha.csr" \
       -subj "/CN=localhost" >/dev/null 2>&1 && \
     printf 'subjectAltName=DNS:localhost\n' > "$TLS_DIR/folha.ext" && \
     openssl x509 -req -in "$TLS_DIR/folha.csr" -CA "$TLS_DIR/inter.pem" \
       -CAkey "$TLS_DIR/inter.key" -CAcreateserial -days 1 \
       -out "$TLS_DIR/folha.pem" -extfile "$TLS_DIR/folha.ext" >/dev/null 2>&1; then
    cat "$TLS_DIR/folha.pem" "$TLS_DIR/inter.pem" > "$TLS_DIR/cadeia.pem"
    ./build/servidor --port "$CHAIN_PORT" --root www \
      --tls-cert "$TLS_DIR/cadeia.pem" --tls-key "$TLS_DIR/folha.key" \
      >>"$LOG_FILE" 2>&1 &
    CHAIN_PID=$!
    for _ in $(seq 1 50); do
      if curl -sk -o /dev/null "https://127.0.0.1:${CHAIN_PORT}/"; then break; fi
      sleep 0.1
    done
    STATUS=$(curl -s --cacert "$TLS_DIR/raiz.pem" -o /dev/null -w '%{http_code}' "https://localhost:${CHAIN_PORT}/")
    check "HTTPS com cadeia de certificados verifica" "200" "$STATUS"
    kill "$CHAIN_PID" 2>/dev/null
    wait "$CHAIN_PID" 2>/dev/null
  fi

  # Fila cheia em HTTPS também recebe 503 (8 trabalhadores presos no
  # handshake + 64 na fila; a próxima conexão é recusada com 503).
  python3 - "$TLS_PORT" <<'PYEOF' &
import socket, sys, time
socks = []
for _ in range(72):
    try:
        socks.append(socket.create_connection(("127.0.0.1", int(sys.argv[1])), timeout=5))
    except OSError:
        break
time.sleep(10)
PYEOF
  FLOOD_PID=$!
  sleep 2
  STATUS=$(curl -sk --max-time 8 -o /dev/null -w '%{http_code}' "https://127.0.0.1:${TLS_PORT}/")
  check "Fila cheia em HTTPS retorna 503" "503" "$STATUS"
  kill "$FLOOD_PID" 2>/dev/null
  wait "$FLOOD_PID" 2>/dev/null
  sleep 0.5

  # Encerramento com handshake TLS travado não espera o timeout.
  python3 - "$TLS_PORT" <<'PYEOF' &
import socket, sys, time
sock = socket.create_connection(("127.0.0.1", int(sys.argv[1])), timeout=5)
time.sleep(10)  # conecta e nunca fala TLS
PYEOF
  HOLDER_PID=$!
  sleep 0.5
  kill "$TLS_PID" 2>/dev/null
  EXITED="nao"
  for _ in $(seq 1 30); do
    if ! kill -0 "$TLS_PID" 2>/dev/null; then EXITED="sim"; break; fi
    sleep 0.1
  done
  check "Encerramento não espera handshake TLS travado" "sim" "$EXITED"
  kill "$HOLDER_PID" 2>/dev/null
  wait "$HOLDER_PID" 2>/dev/null
  wait "$TLS_PID" 2>/dev/null
  rm -rf "$TLS_DIR"
fi

echo
if [ "$FAILURES" -eq 0 ]; then
  echo "Todos os testes passaram."
  exit 0
else
  echo "$FAILURES teste(s) falharam. Log do servidor:"
  cat "$LOG_FILE"
  exit 1
fi
