#include "http.h"

#include <ctype.h>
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
        char c = raw_target[i];
        if (c == '?') {
            break; /* query string nao faz parte do caminho */
        }
        if (c == '%') {
            int hi = hex_value(raw_target[i + 1]);
            int lo = (raw_target[i + 1] != '\0') ? hex_value(raw_target[i + 2]) : -1;
            if (hi < 0 || lo < 0) {
                return -1;
            }
            c = (char)(hi * 16 + lo);
            if (c == '\0') {
                return -1;
            }
            i += 2;
        }
        if (written + 1 >= out_size) {
            return -1;
        }
        out[written++] = c;
    }
    out[written] = '\0';
    return 0;
}

int http_path_escapes_root(const char *decoded_path)
{
    /* Percorre componente a componente: ".." como componente inteiro
       e tentativa de sair da raiz. Nomes como "..arquivo" sao validos. */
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
        if (len == 1 && start[0] == '\\') {
            return 1;
        }
    }
    /* Barra invertida nao e separador no POSIX, mas rejeitamos mesmo
       assim para nao depender do sistema de arquivos. */
    if (strchr(decoded_path, '\\') != NULL) {
        return 1;
    }
    return 0;
}

static void trim(char *text)
{
    size_t len = strlen(text);
    while (len > 0 && (text[len - 1] == '\r' || text[len - 1] == '\n' ||
                       text[len - 1] == ' ' || text[len - 1] == '\t')) {
        text[--len] = '\0';
    }
}

int http_parse_request(const char *buffer, struct http_request *request)
{
    if (buffer == NULL || request == NULL) {
        return -1;
    }
    memset(request, 0, sizeof(*request));
    request->content_length = 0;

    char method[HTTP_MAX_METHOD];
    char target[HTTP_MAX_PATH];
    char version[HTTP_MAX_VERSION];
    int consumed = 0;
    if (sscanf(buffer, "%15s %2047s %15s%n", method, target, version,
               &consumed) != 3) {
        return -1;
    }
    if (strncmp(version, "HTTP/", 5) != 0) {
        return -1;
    }
    for (size_t i = 0; method[i] != '\0'; i++) {
        if (!isupper((unsigned char)method[i])) {
            return -1;
        }
    }

    strcpy(request->method, method);
    strcpy(request->raw_target, target);
    strcpy(request->version, version);
    if (http_decode_path(target, request->path, sizeof(request->path)) != 0) {
        return -1;
    }

    /* HTTP/1.1 mantem a conexao por padrao; HTTP/1.0 fecha. */
    request->keep_alive = (strcmp(version, "HTTP/1.1") == 0);

    const char *line = buffer + consumed;
    while (*line != '\0') {
        while (*line == '\r' || *line == '\n') {
            line++;
        }
        if (*line == '\0') {
            break;
        }
        const char *end = strchr(line, '\n');
        size_t len = end != NULL ? (size_t)(end - line) : strlen(line);
        if (len == 0 || (len == 1 && line[0] == '\r')) {
            break;
        }

        char header[1024];
        if (len >= sizeof(header)) {
            return -1;
        }
        memcpy(header, line, len);
        header[len] = '\0';
        trim(header);

        char *colon = strchr(header, ':');
        if (colon != NULL) {
            *colon = '\0';
            char *value = colon + 1;
            while (*value == ' ' || *value == '\t') {
                value++;
            }
            if (strcasecmp(header, "Connection") == 0) {
                if (strcasestr(value, "close") != NULL) {
                    request->keep_alive = 0;
                } else if (strcasestr(value, "keep-alive") != NULL) {
                    request->keep_alive = 1;
                }
            } else if (strcasecmp(header, "Content-Type") == 0) {
                snprintf(request->content_type, sizeof(request->content_type), "%s", value);
            } else if (strcasecmp(header, "If-None-Match") == 0) {
                snprintf(request->if_none_match, sizeof(request->if_none_match), "%s", value);
            } else if (strcasecmp(header, "Accept-Encoding") == 0) {
                snprintf(request->accept_encoding, sizeof(request->accept_encoding), "%s", value);
            } else if (strcasecmp(header, "Content-Length") == 0) {
                char *endptr = NULL;
                long parsed = strtol(value, &endptr, 10);
                if (endptr != value && parsed >= 0) {
                    request->content_length = parsed;
                }
            }
        }
        line = end != NULL ? end + 1 : line + len;
    }
    return 0;
}

const char *http_status_text(int status)
{
    switch (status) {
    case 200: return "OK";
    case 400: return "Bad Request";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 304: return "Not Modified";
    case 405: return "Method Not Allowed";
    case 413: return "Payload Too Large";
    case 414: return "URI Too Long";
    case 503: return "Service Unavailable";
    case 500: return "Internal Server Error";
    default: return "Unknown";
    }
}
