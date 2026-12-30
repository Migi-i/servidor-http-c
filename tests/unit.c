/* Testes unitários do parser HTTP, da decodificação de caminhos,
   da checagem de traversal e da tabela MIME. Sem rede: chamam as
   funções direto e comparam com o esperado. */
#include "../src/http.h"
#include "../src/mime.h"

#include <stdio.h>
#include <string.h>

static int failures = 0;
static int checks = 0;

#define CHECK(name, condition)                                             \
    do {                                                                   \
        checks++;                                                          \
        if (condition) {                                                   \
            printf("ok   - %s\n", name);                                    \
        } else {                                                           \
            printf("FALHA - %s (linha %d)\n", name, __LINE__);             \
            failures++;                                                    \
        }                                                                  \
    } while (0)

static void test_decode_path(void)
{
    char out[256];
    CHECK("caminho simples", http_decode_path("/index.html", out, sizeof(out)) == 0 &&
          strcmp(out, "/index.html") == 0);
    CHECK("query string removida",
          http_decode_path("/style.css?v=2", out, sizeof(out)) == 0 &&
          strcmp(out, "/style.css") == 0);
    CHECK("percentual decodificado",
          http_decode_path("/olá%20mundo.html", out, sizeof(out)) == 0 &&
          strcmp(out, "/olá mundo.html") == 0);
    CHECK("traversal codificado decodifica para ..",
          http_decode_path("/%2e%2e/Makefile", out, sizeof(out)) == 0 &&
          strcmp(out, "/../Makefile") == 0);
    CHECK("percentual malformado rejeitado",
          http_decode_path("/%zz", out, sizeof(out)) != 0);
    CHECK("percentual incompleto rejeitado",
          http_decode_path("/abc%", out, sizeof(out)) != 0);
    CHECK("byte nulo codificado rejeitado",
          http_decode_path("/%00", out, sizeof(out)) != 0);
    CHECK("sem barra inicial rejeitado",
          http_decode_path("index.html", out, sizeof(out)) != 0);
    char small[4];
    CHECK("buffer pequeno rejeitado",
          http_decode_path("/index.html", small, sizeof(small)) != 0);
}

static void test_path_escapes(void)
{
    CHECK("caminho normal não escapa", http_path_escapes_root("/index.html") == 0);
    CHECK("raiz não escapa", http_path_escapes_root("/") == 0);
    CHECK(".. no início escapa", http_path_escapes_root("/../Makefile") == 1);
    CHECK(".. no meio escapa", http_path_escapes_root("/a/../../etc/passwd") == 1);
    CHECK("..arquivo e nome válido", http_path_escapes_root("/..arquivo") == 0);
    CHECK("arquivo.. e nome válido", http_path_escapes_root("/arquivo..") == 0);
    CHECK("barra invertida rejeitada", http_path_escapes_root("/a\\b") == 1);
    CHECK("pasta com ponto não escapa", http_path_escapes_root("/v1.2/index.html") == 0);
}

static void test_parse_request(void)
{
    struct http_request req;
    const char *get = "GET /index.html HTTP/1.1\r\nHost: localhost\r\n\r\n";
    CHECK("GET simples parseia", http_parse_request(get, &req) == 0);
    CHECK("método lido", strcmp(req.method, "GET") == 0);
    CHECK("caminho lido", strcmp(req.path, "/index.html") == 0);
    CHECK("HTTP/1.1 mantem keep-alive", req.keep_alive == 1);
    CHECK("sem corpo, content-length zero", req.content_length == 0);

    const char *close_req =
        "GET / HTTP/1.1\r\nConnection: close\r\n\r\n";
    CHECK("Connection close desliga keep-alive",
          http_parse_request(close_req, &req) == 0 && req.keep_alive == 0);

    const char *http10 = "GET / HTTP/1.0\r\n\r\n";
    CHECK("HTTP/1.0 fecha por padrão",
          http_parse_request(http10, &req) == 0 && req.keep_alive == 0);

    const char *post =
        "POST /api/echo HTTP/1.1\r\nContent-Type: text/plain\r\n"
        "Content-Length: 10\r\n\r\nola rococo";
    CHECK("POST parseia", http_parse_request(post, &req) == 0);
    CHECK("content-length lido", req.content_length == 10);
    CHECK("content-type lido", strcmp(req.content_type, "text/plain") == 0);

    const char *cache =
        "GET /style.css HTTP/1.1\r\nIf-None-Match: \"abc-123\"\r\n"
        "Accept-Encoding: gzip, deflate\r\n\r\n";
    CHECK("cabeçalhos de cache e compressão parseiam",
          http_parse_request(cache, &req) == 0);
    CHECK("if-none-match lido", strcmp(req.if_none_match, "\"abc-123\"") == 0);
    CHECK("accept-encoding lido", strstr(req.accept_encoding, "gzip") != NULL);

    CHECK("lixo rejeitado", http_parse_request("isto não e http", &req) != 0);
    CHECK("versão invalida rejeitada",
          http_parse_request("GET / FTP/1.0\r\n\r\n", &req) != 0);
    CHECK("método minúsculo parseia (405 é decisão do servidor)",
          http_parse_request("get / HTTP/1.1\r\n\r\n", &req) == 0);
    CHECK("método com caractere inválido rejeitado",
          http_parse_request("G@T / HTTP/1.1\r\n\r\n", &req) != 0);
    CHECK("NULL rejeitado", http_parse_request(NULL, &req) != 0);
}

static void test_status_text(void)
{
    CHECK("200 OK", strcmp(http_status_text(200), "OK") == 0);
    CHECK("304 Not Modified", strcmp(http_status_text(304), "Not Modified") == 0);
    CHECK("404 Not Found", strcmp(http_status_text(404), "Not Found") == 0);
    CHECK("413 Payload Too Large",
          strcmp(http_status_text(413), "Payload Too Large") == 0);
    CHECK("503 Service Unavailable",
          strcmp(http_status_text(503), "Service Unavailable") == 0);
    CHECK("414 URI Too Long",
          strcmp(http_status_text(414), "URI Too Long") == 0);
    CHECK("431 Request Header Fields Too Large",
          strcmp(http_status_text(431),
                 "Request Header Fields Too Large") == 0);
    CHECK("501 Not Implemented",
          strcmp(http_status_text(501), "Not Implemented") == 0);
    CHECK("505 HTTP Version Not Supported",
          strcmp(http_status_text(505), "HTTP Version Not Supported") == 0);
}

static void test_mime(void)
{
    CHECK("html", strncmp(mime_type_for_path("index.html"), "text/html", 9) == 0);
    CHECK("css", strncmp(mime_type_for_path("style.css"), "text/css", 8) == 0);
    CHECK("json", strncmp(mime_type_for_path("dados.json"), "application/json", 16) == 0);
    CHECK("desconhecido vira octet-stream",
          strcmp(mime_type_for_path("arquivo.xyz123"),
                 "application/octet-stream") == 0);
}

/* Framing estrito: é aqui que o request smuggling mora. */
static void test_framing(void)
{
    struct http_request req;
    CHECK("Content-Length duplicado igual rejeitado",
          http_parse_request("POST /api/echo HTTP/1.1\r\n"
                             "Content-Length: 3\r\nContent-Length: 3\r\n\r\nabc",
                             &req) != 0);
    CHECK("Content-Length duplicado diferente rejeitado",
          http_parse_request("POST /api/echo HTTP/1.1\r\n"
                             "Content-Length: 3\r\nContent-Length: 4\r\n\r\nabc",
                             &req) != 0);
    CHECK("Content-Length negativo rejeitado",
          http_parse_request("POST / HTTP/1.1\r\nContent-Length: -1\r\n\r\n",
                             &req) != 0);
    CHECK("Content-Length com lixo rejeitado",
          http_parse_request("POST / HTTP/1.1\r\nContent-Length: 3x\r\n\r\n",
                             &req) != 0);
    CHECK("Content-Length com sinal rejeitado",
          http_parse_request("POST / HTTP/1.1\r\nContent-Length: +3\r\n\r\n",
                             &req) != 0);
    CHECK("Content-Length vazio rejeitado",
          http_parse_request("POST / HTTP/1.1\r\nContent-Length:\r\n\r\n",
                             &req) != 0);
    CHECK("Content-Length gigante satura para virar 413",
          http_parse_request("POST / HTTP/1.1\r\n"
                             "Content-Length: 99999999999999999999\r\n\r\n",
                             &req) == 0 && req.content_length > 65536);
    CHECK("Transfer-Encoding chunked é sinalizado",
          http_parse_request("POST /api/echo HTTP/1.1\r\n"
                             "Transfer-Encoding: chunked\r\n\r\n",
                             &req) == 0 && req.transfer_encoding == 1);
    CHECK("Transfer-Encoding com Content-Length rejeitado",
          http_parse_request("POST /api/echo HTTP/1.1\r\n"
                             "Transfer-Encoding: chunked\r\n"
                             "Content-Length: 3\r\n\r\n",
                             &req) != 0);
    CHECK("Transfer-Encoding identity não sinaliza",
          http_parse_request("POST /api/echo HTTP/1.1\r\n"
                             "Transfer-Encoding: identity\r\n"
                             "Content-Length: 0\r\n\r\n",
                             &req) == 0 && req.transfer_encoding == 0);
    CHECK("cabeçalhos só com LF rejeitados",
          http_parse_request("GET / HTTP/1.1\nHost: x\n\n", &req) != 0);
    CHECK("CR solto rejeitado",
          http_parse_request("GET / HTTP/1.1\rHost: x\r\n\r\n", &req) != 0);
    CHECK("continuação de linha (obs-fold) rejeitada",
          http_parse_request("GET / HTTP/1.1\r\nHost: x\r\n y\r\n\r\n",
                             &req) != 0);
    CHECK("cabeçalho sem dois-pontos rejeitado",
          http_parse_request("GET / HTTP/1.1\r\nHost x\r\n\r\n", &req) != 0);
    CHECK("nome de cabeçalho com espaço rejeitado",
          http_parse_request("GET / HTTP/1.1\r\nHo st: x\r\n\r\n", &req) != 0);
    CHECK("sem linha vazia final rejeitado",
          http_parse_request("GET / HTTP/1.1\r\nHost: x\r\n", &req) != 0);
    CHECK("espaço duplo na linha de requisição rejeitado",
          http_parse_request("GET  / HTTP/1.1\r\n\r\n", &req) != 0);
    CHECK("Connection: enclose não fecha a conexão",
          http_parse_request("GET / HTTP/1.1\r\nConnection: enclose\r\n\r\n",
                             &req) == 0 && req.keep_alive == 1);
    CHECK("Expect: 100-continue é sinalizado",
          http_parse_request("POST /api/echo HTTP/1.1\r\n"
                             "Expect: 100-continue\r\n"
                             "Content-Length: 3\r\n\r\n",
                             &req) == 0 && req.expect_continue == 1);
    CHECK("versão HTTP/2.0 retorna código de versão",
          http_parse_request("GET / HTTP/2.0\r\n\r\n", &req) ==
              HTTP_PARSE_VERSION_NOT_SUPPORTED);
    char long_request[4096];
    char long_target[2200];
    memset(long_target, 'a', sizeof(long_target) - 1);
    long_target[0] = '/';
    long_target[sizeof(long_target) - 1] = '\0';
    snprintf(long_request, sizeof(long_request), "GET %s HTTP/1.1\r\n\r\n",
             long_target);
    CHECK("URI longa retorna código de URI longa",
          http_parse_request(long_request, &req) ==
              HTTP_PARSE_URI_TOO_LONG);
    /* Limites de cabeçalho têm código próprio (vira 431 no
       servidor), diferente de requisição inválida (400). */
    char big_value[1200];
    memset(big_value, 'a', sizeof(big_value) - 1);
    big_value[sizeof(big_value) - 1] = '\0';
    snprintf(long_request, sizeof(long_request),
             "GET / HTTP/1.1\r\nX-Grande: %s\r\n\r\n", big_value);
    CHECK("valor de cabeçalho gigante retorna código de cabeçalho grande",
          http_parse_request(long_request, &req) ==
              HTTP_PARSE_HEADERS_TOO_LARGE);
    char medium_value[600];
    memset(medium_value, 'b', sizeof(medium_value) - 1);
    medium_value[sizeof(medium_value) - 1] = '\0';
    snprintf(long_request, sizeof(long_request),
             "GET / HTTP/1.1\r\nAccept-Encoding: %s\r\n\r\n", medium_value);
    CHECK("Accept-Encoding gigante retorna código de cabeçalho grande",
          http_parse_request(long_request, &req) ==
              HTTP_PARSE_HEADERS_TOO_LARGE);
    char many_headers[4096];
    strcpy(many_headers, "GET / HTTP/1.1\r\n");
    for (int i = 0; i < 101; i++) {
        strcat(many_headers, "X-A: 1\r\n");
    }
    strcat(many_headers, "\r\n");
    CHECK("cabeçalhos demais retorna código de cabeçalho grande",
          http_parse_request(many_headers, &req) ==
              HTTP_PARSE_HEADERS_TOO_LARGE);
    char out[256];
    CHECK("controle codificado no caminho rejeitado",
          http_decode_path("/%0aetc", out, sizeof(out)) != 0);
    CHECK("escape codificado no caminho rejeitado",
          http_decode_path("/%1b[31m", out, sizeof(out)) != 0);
}

static void test_accepts_gzip(void)
{
    CHECK("gzip aceito", http_accepts_gzip("gzip") == 1);
    CHECK("gzip na lista aceito",
          http_accepts_gzip("deflate, gzip") == 1);
    CHECK("GZIP maiúsculo aceito", http_accepts_gzip("GZIP") == 1);
    CHECK("xgzip não é gzip", http_accepts_gzip("xgzip") == 0);
    CHECK("gzipx não é gzip", http_accepts_gzip("gzipx") == 0);
    CHECK("gzip;q=0 recusa", http_accepts_gzip("gzip;q=0") == 0);
    CHECK("gzip;q=0.0 recusa", http_accepts_gzip("gzip;q=0.0") == 0);
    CHECK("gzip;q=0.5 aceita", http_accepts_gzip("gzip;q=0.5") == 1);
    CHECK("curinga aceita", http_accepts_gzip("*") == 1);
    CHECK("gzip;q=0 vence o curinga",
          http_accepts_gzip("gzip;q=0, *;q=1") == 0);
    CHECK("q inválido ignora o token",
          http_accepts_gzip("gzip;q=abc") == 0);
    CHECK("sem cabeçalho não aceita", http_accepts_gzip(NULL) == 0);
    CHECK("cabeçalho vazio não aceita", http_accepts_gzip("") == 0);
}

int main(void)
{
    test_decode_path();
    test_path_escapes();
    test_parse_request();
    test_framing();
    test_accepts_gzip();
    test_status_text();
    test_mime();
    printf("\n%d verificações, %d falha(s).\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
