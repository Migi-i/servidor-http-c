/* Testes unitarios do parser HTTP, da decodificacao de caminhos,
   da checagem de traversal e da tabela MIME. Sem rede: chamam as
   funcoes direto e comparam com o esperado. */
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
          http_decode_path("/ola%20mundo.html", out, sizeof(out)) == 0 &&
          strcmp(out, "/ola mundo.html") == 0);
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
    CHECK("caminho normal nao escapa", http_path_escapes_root("/index.html") == 0);
    CHECK("raiz nao escapa", http_path_escapes_root("/") == 0);
    CHECK(".. no inicio escapa", http_path_escapes_root("/../Makefile") == 1);
    CHECK(".. no meio escapa", http_path_escapes_root("/a/../../etc/passwd") == 1);
    CHECK("..arquivo e nome valido", http_path_escapes_root("/..arquivo") == 0);
    CHECK("arquivo.. e nome valido", http_path_escapes_root("/arquivo..") == 0);
    CHECK("barra invertida rejeitada", http_path_escapes_root("/a\\b") == 1);
    CHECK("pasta com ponto nao escapa", http_path_escapes_root("/v1.2/index.html") == 0);
}

static void test_parse_request(void)
{
    struct http_request req;
    const char *get = "GET /index.html HTTP/1.1\r\nHost: localhost\r\n\r\n";
    CHECK("GET simples parseia", http_parse_request(get, &req) == 0);
    CHECK("metodo lido", strcmp(req.method, "GET") == 0);
    CHECK("caminho lido", strcmp(req.path, "/index.html") == 0);
    CHECK("HTTP/1.1 mantem keep-alive", req.keep_alive == 1);
    CHECK("sem corpo, content-length zero", req.content_length == 0);

    const char *close_req =
        "GET / HTTP/1.1\r\nConnection: close\r\n\r\n";
    CHECK("Connection close desliga keep-alive",
          http_parse_request(close_req, &req) == 0 && req.keep_alive == 0);

    const char *http10 = "GET / HTTP/1.0\r\n\r\n";
    CHECK("HTTP/1.0 fecha por padrao",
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
    CHECK("cabecalhos de cache e compressao parseiam",
          http_parse_request(cache, &req) == 0);
    CHECK("if-none-match lido", strcmp(req.if_none_match, "\"abc-123\"") == 0);
    CHECK("accept-encoding lido", strstr(req.accept_encoding, "gzip") != NULL);

    CHECK("lixo rejeitado", http_parse_request("isto nao e http", &req) != 0);
    CHECK("versao invalida rejeitada",
          http_parse_request("GET / FTP/1.0\r\n\r\n", &req) != 0);
    CHECK("metodo minusculo rejeitado",
          http_parse_request("get / HTTP/1.1\r\n\r\n", &req) != 0);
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

int main(void)
{
    test_decode_path();
    test_path_escapes();
    test_parse_request();
    test_status_text();
    test_mime();
    printf("\n%d verificacoes, %d falha(s).\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
