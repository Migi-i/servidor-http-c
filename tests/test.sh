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

# 8. Metodo nao suportado
STATUS=$(curl -s -X POST -o /dev/null -w '%{http_code}' "$BASE/")
check "POST retorna 405" "405" "$STATUS"

# 9. Keep-alive: duas requisicoes na mesma conexao do curl
OUTPUT=$(curl -s -v "$BASE/" "$BASE/sobre.html" 2>&1)
check_contains "Keep-alive reutiliza a conexao" "Re-using existing connection" "$OUTPUT"

# 10. Query string nao quebra a resolucao do arquivo
STATUS=$(curl -s -o /dev/null -w '%{http_code}' "$BASE/style.css?v=2")
check "Query string e ignorada no caminho" "200" "$STATUS"

echo
if [ "$FAILURES" -eq 0 ]; then
  echo "Todos os testes passaram."
  exit 0
else
  echo "$FAILURES teste(s) falharam. Log do servidor:"
  cat "$LOG_FILE"
  exit 1
fi
