#include "http.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static int hex_value(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int http_decode_path(const char *raw_target, char *out, size_t out_size)
{
    if (raw_target == NULL || out == NULL || out_size == 0) {
        return -1;
    }
    if (raw_target[0] != '/') {
        return -1;
    }

    size_t written = 0;
    for (size_t i = 0; raw_target[i] != '\0'; i++) {
        unsigned char c = (unsigned char)raw_target[i];
        if (c == '?') {
            break; /* query string não faz parte do caminho */
        }
        if (c == '%') {
            int hi = hex_value(raw_target[i + 1]);
            int lo = (raw_target[i + 1] != '\0') ? hex_value(raw_target[i + 2]) : -1;
            if (hi < 0 || lo < 0) {
                return -1;
            }
            c = (unsigned char)(hi * 16 + lo);
            i += 2;
        }
        /* Byte nulo e caracteres de controle (crus ou codificados,
           como %0a) não têm lugar num caminho: rejeita. */
        if (c < 0x20 || c == 0x7f) {
            return -1;
        }
        if (written + 1 >= out_size) {
            return -1;
        }
        out[written++] = (char)c;
    }
    out[written] = '\0';
    return 0;
}

int http_path_escapes_root(const char *decoded_path)
{
    /* Percorre componente a componente: ".." como componente inteiro
       é tentativa de sair da raiz. Nomes como "..arquivo" são válidos. */
    const char *p = decoded_path;
    while (*p != '\0') {
        while (*p == '/') {
            p++;
        }
        const char *start = p;
        while (*p != '\0' && *p != '/') {
            p++;
        }
        size_t len = (size_t)(p - start);
        if (len == 2 && start[0] == '.' && start[1] == '.') {
            return 1;
        }
    }
    /* Barra invertida não é separador no POSIX, mas rejeitamos mesmo
       assim para não depender do sistema de arquivos. */
    if (strchr(decoded_path, '\\') != NULL) {
        return 1;
    }
    return 0;
}

/* Caractere válido num token HTTP (método e nome de cabeçalho). */
static int is_token_char(unsigned char c)
{
    if (isalnum(c)) return 1;
    return strchr("!#$%&'*+-.^_`|~", c) != NULL;
}

/* Copia o valor de um cabeçalho; -1 se não couber (truncar em
   silêncio poderia mudar o sentido, por exemplo de um q=0). */
static int copy_value(char *dst, size_t dst_size, const char *value)
{
    size_t len = strlen(value);
    if (len + 1 > dst_size) {
        return -1;
    }
    memcpy(dst, value, len + 1);
    return 0;
}

/* Acrescenta um valor repetido separado por vírgula (Accept-Encoding
   pode vir em várias linhas e vale a junção delas). */
static int append_value(char *dst, size_t dst_size, const char *value)
{
    size_t current = strlen(dst);
    size_t len = strlen(value);
    if (current == 0) {
        return copy_value(dst, dst_size, value);
    }
    if (current + 2 + len + 1 > dst_size) {
        return -1;
    }
    dst[current] = ',';
    dst[current + 1] = ' ';
    memcpy(dst + current + 2, value, len + 1);
    return 0;
}

/* Percorre os tokens de uma lista separada por vírgulas chamando o
   callback com cada token já sem espaços e sem parâmetros (;...).
   Retorna -1 se algum token for vazio. */
typedef int (*token_fn)(const char *token, size_t len, void *ctx);

static int for_each_token(const char *value, token_fn fn, void *ctx)
{
    const char *p = value;
    for (;;) {
        const char *comma = strchr(p, ',');
        const char *end = comma != NULL ? comma : p + strlen(p);
        const char *semi = memchr(p, ';', (size_t)(end - p));
        const char *token_end = semi != NULL ? semi : end;
        while (p < token_end && (*p == ' ' || *p == '\t')) p++;
        while (token_end > p && (token_end[-1] == ' ' || token_end[-1] == '\t')) {
            token_end--;
        }
        if (token_end == p) {
            return -1;
        }
        if (fn(p, (size_t)(token_end - p), ctx) != 0) {
            return -1;
        }
        if (comma == NULL) {
            return 0;
        }
        p = comma + 1;
    }
}

static int token_equals(const char *token, size_t len, const char *word)
{
    return len == strlen(word) && strncasecmp(token, word, len) == 0;
}

struct connection_ctx {
    int *keep_alive;
};

static int connection_token(const char *token, size_t len, void *ctx)
{
    struct connection_ctx *c = ctx;
    if (token_equals(token, len, "close")) {
        *c->keep_alive = 0;
    } else if (token_equals(token, len, "keep-alive")) {
        *c->keep_alive = 1;
    }
    return 0;
}

struct transfer_ctx {
    int *transfer_encoding;
};

static int transfer_token(const char *token, size_t len, void *ctx)
{
    struct transfer_ctx *c = ctx;
    if (!token_equals(token, len, "identity")) {
        *c->transfer_encoding = 1;
    }
    return 0;
}

/* Content-Length estrito: só dígitos, sem sinal e sem lixo depois.
   Valor gigante satura em LONG_MAX para o servidor responder 413. */
static int parse_content_length(const char *value, long *out)
{
    if (*value == '\0') {
        return -1;
    }
    for (const char *p = value; *p != '\0'; p++) {
        if (!isdigit((unsigned char)*p)) {
            return -1;
        }
    }
    errno = 0;
    char *endptr = NULL;
    long long parsed = strtoll(value, &endptr, 10);
    if (errno == ERANGE || parsed > LONG_MAX) {
        *out = LONG_MAX;
        return 0;
    }
    *out = (long)parsed;
    return 0;
}

int http_parse_request(const char *buffer, struct http_request *request)
{
    if (buffer == NULL || request == NULL) {
        return HTTP_PARSE_INVALID;
    }
    memset(request, 0, sizeof(*request));
    request->content_length = 0;

    /* O bloco inteiro: só CRLF como fim de linha (LF ou CR soltos
       são rejeitados) e nenhum caractere de controle além de tab. */
    for (size_t i = 0; buffer[i] != '\0'; i++) {
        unsigned char c = (unsigned char)buffer[i];
        if (c == '\r') {
            if (buffer[i + 1] != '\n') return HTTP_PARSE_INVALID;
        } else if (c == '\n') {
            if (i == 0 || buffer[i - 1] != '\r') return HTTP_PARSE_INVALID;
        } else if ((c < 0x20 && c != '\t') || c == 0x7f) {
            return HTTP_PARSE_INVALID;
        }
    }

    /* Linha de requisição: MÉTODO ESPAÇO alvo ESPAÇO versão, com um
       espaço só entre cada parte e nada depois da versão. */
    const char *line_end = strstr(buffer, "\r\n");
    if (line_end == NULL) {
        return HTTP_PARSE_INVALID;
    }
    const char *sp1 = memchr(buffer, ' ', (size_t)(line_end - buffer));
    if (sp1 == NULL || sp1 == buffer) {
        return HTTP_PARSE_INVALID;
    }
    const char *sp2 = memchr(sp1 + 1, ' ', (size_t)(line_end - (sp1 + 1)));
    if (sp2 == NULL || sp2 == sp1 + 1) {
        return HTTP_PARSE_INVALID;
    }
    if (memchr(sp2 + 1, ' ', (size_t)(line_end - (sp2 + 1))) != NULL ||
        memchr(buffer, '\t', (size_t)(line_end - buffer)) != NULL) {
        return HTTP_PARSE_INVALID;
    }

    size_t method_len = (size_t)(sp1 - buffer);
    size_t target_len = (size_t)(sp2 - (sp1 + 1));
    size_t version_len = (size_t)(line_end - (sp2 + 1));
    if (method_len >= HTTP_MAX_METHOD || version_len >= HTTP_MAX_VERSION) {
        return HTTP_PARSE_INVALID;
    }
    if (target_len >= HTTP_MAX_PATH) {
        return HTTP_PARSE_URI_TOO_LONG;
    }
    for (size_t i = 0; i < method_len; i++) {
        if (!is_token_char((unsigned char)buffer[i])) {
            return HTTP_PARSE_INVALID;
        }
    }
    memcpy(request->method, buffer, method_len);
    request->method[method_len] = '\0';
    memcpy(request->raw_target, sp1 + 1, target_len);
    request->raw_target[target_len] = '\0';
    memcpy(request->version, sp2 + 1, version_len);
    request->version[version_len] = '\0';

    if (strcmp(request->version, "HTTP/1.1") == 0) {
        request->keep_alive = 1; /* HTTP/1.1 mantém a conexão por padrão */
    } else if (strcmp(request->version, "HTTP/1.0") == 0) {
        request->keep_alive = 0; /* HTTP/1.0 fecha por padrão */
    } else if (strncmp(request->version, "HTTP/", 5) == 0) {
        return HTTP_PARSE_VERSION_NOT_SUPPORTED;
    } else {
        return HTTP_PARSE_INVALID;
    }

    if (http_decode_path(request->raw_target, request->path,
                         sizeof(request->path)) != 0) {
        return HTTP_PARSE_INVALID;
    }

    int seen_content_length = 0;
    int header_count = 0;
    const char *line = line_end + 2;
    for (;;) {
        const char *end = strstr(line, "\r\n");
        if (end == NULL) {
            return HTTP_PARSE_INVALID; /* sem linha vazia final */
        }
        if (end == line) {
            break; /* linha vazia: fim dos cabeçalhos */
        }
        if (++header_count > 100) {
            return HTTP_PARSE_HEADERS_TOO_LARGE;
        }
        if (line[0] == ' ' || line[0] == '\t') {
            return HTTP_PARSE_INVALID; /* obs-fold não é aceito */
        }
        const char *colon = memchr(line, ':', (size_t)(end - line));
        if (colon == NULL || colon == line) {
            return HTTP_PARSE_INVALID;
        }
        for (const char *p = line; p < colon; p++) {
            if (!is_token_char((unsigned char)*p)) {
                return HTTP_PARSE_INVALID;
            }
        }
        char name[64];
        size_t name_len = (size_t)(colon - line);
        if (name_len >= sizeof(name)) {
            line = end + 2; /* cabeçalho desconhecido e longo: ignora */
            continue;
        }
        memcpy(name, line, name_len);
        name[name_len] = '\0';

        /* Valor sem os espaços das pontas, numa cópia terminada. */
        const char *value_start = colon + 1;
        const char *value_end = end;
        while (value_start < value_end &&
               (*value_start == ' ' || *value_start == '\t')) {
            value_start++;
        }
        while (value_end > value_start &&
               (value_end[-1] == ' ' || value_end[-1] == '\t')) {
            value_end--;
        }
        char value[1024];
        size_t value_len = (size_t)(value_end - value_start);
        if (value_len >= sizeof(value)) {
            return HTTP_PARSE_HEADERS_TOO_LARGE;
        }
        memcpy(value, value_start, value_len);
        value[value_len] = '\0';

        if (strcasecmp(name, "Connection") == 0) {
            struct connection_ctx ctx = { &request->keep_alive };
            if (for_each_token(value, connection_token, &ctx) != 0) {
                return HTTP_PARSE_INVALID;
            }
        } else if (strcasecmp(name, "Content-Length") == 0) {
            /* Duplicado é rejeitado mesmo se os valores forem iguais:
               não há motivo legítimo e é vetor clássico de smuggling. */
            if (seen_content_length) {
                return HTTP_PARSE_INVALID;
            }
            seen_content_length = 1;
            if (parse_content_length(value, &request->content_length) != 0) {
                return HTTP_PARSE_INVALID;
            }
        } else if (strcasecmp(name, "Transfer-Encoding") == 0) {
            struct transfer_ctx ctx = { &request->transfer_encoding };
            if (for_each_token(value, transfer_token, &ctx) != 0) {
                return HTTP_PARSE_INVALID;
            }
        } else if (strcasecmp(name, "Expect") == 0) {
            if (strcasecmp(value, "100-continue") == 0) {
                request->expect_continue = 1;
            }
        } else if (strcasecmp(name, "Content-Type") == 0) {
            if (copy_value(request->content_type,
                           sizeof(request->content_type), value) != 0) {
                return HTTP_PARSE_HEADERS_TOO_LARGE;
            }
        } else if (strcasecmp(name, "If-None-Match") == 0) {
            if (append_value(request->if_none_match,
                             sizeof(request->if_none_match), value) != 0) {
                return HTTP_PARSE_HEADERS_TOO_LARGE;
            }
        } else if (strcasecmp(name, "Accept-Encoding") == 0) {
            if (append_value(request->accept_encoding,
                             sizeof(request->accept_encoding), value) != 0) {
                return HTTP_PARSE_HEADERS_TOO_LARGE;
            }
        }
        line = end + 2;
    }

    /* Transfer-Encoding junto de Content-Length é a receita do
       request smuggling: rejeita em vez de escolher um dos dois. */
    if (request->transfer_encoding && seen_content_length) {
        return HTTP_PARSE_INVALID;
    }
    return HTTP_PARSE_OK;
}

int http_accepts_gzip(const char *accept_encoding)
{
    if (accept_encoding == NULL || accept_encoding[0] == '\0') {
        return 0;
    }
    double gzip_q = -1.0; /* -1 = não mencionado */
    double star_q = -1.0;
    const char *p = accept_encoding;
    for (;;) {
        const char *comma = strchr(p, ',');
        const char *end = comma != NULL ? comma : p + strlen(p);
        const char *semi = memchr(p, ';', (size_t)(end - p));
        const char *token_end = semi != NULL ? semi : end;
        while (p < token_end && (*p == ' ' || *p == '\t')) p++;
        while (token_end > p && (token_end[-1] == ' ' || token_end[-1] == '\t')) {
            token_end--;
        }
        int is_gzip = token_equals(p, (size_t)(token_end - p), "gzip");
        int is_star = token_equals(p, (size_t)(token_end - p), "*");
        if (is_gzip || is_star) {
            double q = 1.0;
            int q_valid = 1;
            /* Procura um parâmetro q= entre os ';' deste item. */
            const char *param = semi;
            while (param != NULL && param < end) {
                const char *next = memchr(param + 1, ';',
                                          (size_t)(end - (param + 1)));
                const char *param_end = next != NULL ? next : end;
                const char *s = param + 1;
                while (s < param_end && (*s == ' ' || *s == '\t')) s++;
                if (s + 1 < param_end && (s[0] == 'q' || s[0] == 'Q') &&
                    s[1] == '=') {
                    char *endptr = NULL;
                    q = strtod(s + 2, &endptr);
                    if (endptr == s + 2 || q < 0.0 || q > 1.0) {
                        q_valid = 0;
                    }
                    while (endptr != NULL && endptr < param_end &&
                           (*endptr == ' ' || *endptr == '\t')) {
                        endptr++;
                    }
                    if (endptr != param_end) {
                        q_valid = 0;
                    }
                }
                param = next;
            }
            if (q_valid) {
                if (is_gzip) gzip_q = q;
                if (is_star) star_q = q;
            }
        }
        if (comma == NULL) {
            break;
        }
        p = comma + 1;
    }
    if (gzip_q >= 0.0) {
        return gzip_q > 0.0;
    }
    return star_q > 0.0;
}

const char *http_status_text(int status)
{
    switch (status) {
    case 200: return "OK";
    case 304: return "Not Modified";
    case 400: return "Bad Request";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 413: return "Payload Too Large";
    case 414: return "URI Too Long";
    case 431: return "Request Header Fields Too Large";
    case 500: return "Internal Server Error";
    case 501: return "Not Implemented";
    case 503: return "Service Unavailable";
    case 505: return "HTTP Version Not Supported";
    default: return "Unknown";
    }
}
