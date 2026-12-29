#!/usr/bin/env bash
# Testes de integracao: sobe o servidor, faz requisicoes com curl
# e valida status, conteudo, MIME, traversal e keep-alive.
set -u

cd "$(dirname "$0")/.."

PORT="${TEST_PORT:-18080}"
BASE="http://127.0.0.1:${PORT}"
LOG_FILE="$(mktemp)"
FAILURES=0

./build/servidor --port "$PORT" --root www >"$LOG_FILE" 2>&1 &
SERVER_PID=$!

cleanup() {
  kill "$SERVER_PID" 2>/dev/null
  wait "$SERVER_PID" 2>/dev/null
  rm -f "$LOG_FILE"
}
trap cleanup EXIT

# Espera o servidor aceitar conexoes.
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
    echo "FALHA - $name (nao encontrou: $needle)"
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

# 8. Metodo nao suportado fora da API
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

# 8e. API: rota desconhecida e metodo errado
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
check "Sem Accept-Encoding nao comprime" "nao" "$GZIP_SEM_PEDIR"

# 9. Keep-alive: duas requisicoes na mesma conexao do curl
OUTPUT=$(curl -s -v "$BASE/" "$BASE/sobre.html" 2>&1)
check_contains "Keep-alive reutiliza a conexao" "Re-using existing connection" "$OUTPUT"

# 10. Query string nao quebra a resolucao do arquivo
STATUS=$(curl -s -o /dev/null -w '%{http_code}' "$BASE/style.css?v=2")
check "Query string e ignorada no caminho" "200" "$STATUS"

# 11. Concorrencia: 20 requisicoes em paralelo, todas 200
rm -f /tmp/paralelo.txt
PIDS=""
for _ in $(seq 1 20); do
  ( curl -s -o /dev/null -w '%{http_code}\n' "$BASE/" >> /tmp/paralelo.txt ) &
  PIDS="$PIDS $!"
done
wait $PIDS
PARALLEL_OK=$(grep -c '^200$' /tmp/paralelo.txt || true)
rm -f /tmp/paralelo.txt
check "20 requisicoes em paralelo retornam 200" "20" "$PARALLEL_OK"

# 12. HTTPS com certificado autoassinado gerado na hora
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
  kill "$TLS_PID" 2>/dev/null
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
