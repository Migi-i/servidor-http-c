#ifndef HTTP_H
#define HTTP_H

#include <stddef.h>

#define HTTP_MAX_PATH 2048
#define HTTP_MAX_METHOD 16
#define HTTP_MAX_VERSION 16
#define HTTP_MAX_CONTENT_TYPE 128
#define HTTP_MAX_HEADER_VALUE 512

struct http_request {
    char method[HTTP_MAX_METHOD];
    char raw_target[HTTP_MAX_PATH];
    char path[HTTP_MAX_PATH]; /* decodificado, sem query string */
    char version[HTTP_MAX_VERSION];
    int keep_alive;
    long content_length;
    char content_type[HTTP_MAX_CONTENT_TYPE];
    char if_none_match[HTTP_MAX_HEADER_VALUE];
    char accept_encoding[HTTP_MAX_HEADER_VALUE];
};

/* Faz o parse de uma requisicao completa (cabecalhos terminados em linha
   vazia). Retorna 0 em sucesso e -1 se a requisicao for invalida. */
int http_parse_request(const char *buffer, struct http_request *request);

/* Decodifica %XX e remove a query string. Retorna -1 em entrada invalida
   (percentual malformado, byte nulo ou caminho longo demais). */
int http_decode_path(const char *raw_target, char *out, size_t out_size);

/* Retorna 1 se o caminho decodificado tenta escapar da raiz servida
   (componentes ".."), e 0 caso contrario. */
int http_path_escapes_root(const char *decoded_path);

const char *http_status_text(int status);

#endif
