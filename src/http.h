#ifndef HTTP_H
#define HTTP_H

#include <stddef.h>

#define HTTP_MAX_PATH 2048
#define HTTP_MAX_METHOD 16
#define HTTP_MAX_VERSION 16
#define HTTP_MAX_CONTENT_TYPE 128
#define HTTP_MAX_HEADER_VALUE 512

/* Códigos de retorno de http_parse_request. */
#define HTTP_PARSE_OK 0
#define HTTP_PARSE_INVALID (-1)
#define HTTP_PARSE_URI_TOO_LONG (-2)
#define HTTP_PARSE_VERSION_NOT_SUPPORTED (-3)
#define HTTP_PARSE_HEADERS_TOO_LARGE (-4)

struct http_request {
    char method[HTTP_MAX_METHOD];
    char raw_target[HTTP_MAX_PATH];
    char path[HTTP_MAX_PATH]; /* decodificado, sem query string */
    char version[HTTP_MAX_VERSION];
    int keep_alive;
    long content_length;
    int transfer_encoding; /* Transfer-Encoding além de "identity" */
    int expect_continue;   /* Expect: 100-continue */
    char content_type[HTTP_MAX_CONTENT_TYPE];
    char if_none_match[HTTP_MAX_HEADER_VALUE];
    char accept_encoding[HTTP_MAX_HEADER_VALUE];
};

/* Faz o parse de uma requisição completa (cabeçalhos terminados em
   linha vazia, linhas terminadas em CRLF). Retorna HTTP_PARSE_OK em
   sucesso ou um dos códigos de erro acima. A validação é estrita de
   propósito: Content-Length duplicado, negativo ou com lixo,
   Transfer-Encoding junto de Content-Length, linha de cabeçalho sem
   dois-pontos, continuação de linha (obs-fold) e LF solto são
   rejeitados, porque é assim que requisições contrabandeadas
   (request smuggling) dessincronizam conexões keep-alive. */
int http_parse_request(const char *buffer, struct http_request *request);

/* Decodifica %XX e remove a query string. Retorna -1 em entrada
   inválida (percentual malformado, byte nulo, caractere de controle
   ou caminho longo demais). */
int http_decode_path(const char *raw_target, char *out, size_t out_size);

/* Retorna 1 se o caminho decodificado tenta escapar da raiz servida
   (componentes ".."), e 0 caso contrário. */
int http_path_escapes_root(const char *decoded_path);

/* Retorna 1 se o valor de Accept-Encoding aceita gzip de verdade:
   token exato "gzip" (ou "*") com q maior que zero. Substrings como
   "xgzip" não contam e "gzip;q=0" recusa. */
int http_accepts_gzip(const char *accept_encoding);

const char *http_status_text(int status);

#endif
