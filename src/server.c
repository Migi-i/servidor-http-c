#include "server.h"

#include "http.h"
#include "mime.h"

#include <arpa/inet.h>
#include <errno.h>
#include <limits.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

#define BACKLOG 128
#define REQUEST_BUFFER_SIZE 16384
#define FILE_BUFFER_SIZE 16384
#define KEEP_ALIVE_TIMEOUT_SEC 5
#define MAX_BODY_SIZE 65536

static volatile sig_atomic_t g_stop = 0;

static void handle_stop_signal(int signo)
{
    (void)signo;
    g_stop = 1;
}

static void handle_child_signal(int signo)
{
    (void)signo;
    int saved_errno = errno;
    while (waitpid(-1, NULL, WNOHANG) > 0) {
        /* recolhe filhos encerrados para nao deixar zumbis */
    }
    errno = saved_errno;
}

static void log_request(const char *client_ip, const struct http_request *req,
                        int status, long bytes_sent)
{
    char timestamp[32];
    time_t now = time(NULL);
    struct tm tm_info;
    localtime_r(&now, &tm_info);
    strftime(timestamp, sizeof(timestamp), "%Y-%m-%d %H:%M:%S", &tm_info);
    printf("[%s] %s \"%s %s %s\" %d %ld\n", timestamp, client_ip,
           req->method, req->raw_target, req->version, status, bytes_sent);
    fflush(stdout);
}

/* Envia todos os bytes, lidando com escritas parciais e EINTR. */
static int send_all(int fd, const void *data, size_t length)
{
    const char *p = (const char *)data;
    while (length > 0) {
        ssize_t sent = send(fd, p, length, 0);
        if (sent < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        p += sent;
        length -= (size_t)sent;
    }
    return 0;
}

static void format_http_date(char *out, size_t out_size)
{
    time_t now = time(NULL);
    struct tm tm_info;
    gmtime_r(&now, &tm_info);
    strftime(out, out_size, "%a, %d %b %Y %H:%M:%S GMT", &tm_info);
}

/* Envia cabecalhos de resposta. extra_header pode ser NULL. */
static int send_headers(int fd, int status, const char *content_type,
                        long content_length, int keep_alive,
                        const char *extra_header)
{
    char date[64];
    format_http_date(date, sizeof(date));

    char headers[1024];
    int written = snprintf(
        headers, sizeof(headers),
        "HTTP/1.1 %d %s\r\n"
        "Date: %s\r\n"
        "Server: servidor-http-c\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %ld\r\n"
        "Connection: %s\r\n"
        "%s"
        "\r\n",
        status, http_status_text(status), date, content_type, content_length,
        keep_alive ? "keep-alive" : "close",
        extra_header != NULL ? extra_header : "");
    if (written < 0 || (size_t)written >= sizeof(headers)) {
        return -1;
    }
    return send_all(fd, headers, (size_t)written);
}

/* Pagina de erro simples, no mesmo espirito visual da pagina inicial. */
static long send_error_page(int fd, int status, int keep_alive, int head_only)
{
    char body[1024];
    int body_len = snprintf(
        body, sizeof(body),
        "<!DOCTYPE html>\n<html lang=\"pt-BR\">\n<head>\n"
        "<meta charset=\"utf-8\">\n<title>%d %s</title>\n"
        "<link rel=\"stylesheet\" href=\"/style.css\">\n</head>\n"
        "<body><main class=\"card\">\n<h1>%d</h1>\n<p>%s</p>\n"
        "<p><a href=\"/\">Voltar para a pagina inicial</a></p>\n"
        "</main></body>\n</html>\n",
        status, http_status_text(status), status, http_status_text(status));
    if (body_len < 0) {
        return 0;
    }
    const char *extra = (status == 405) ? "Allow: GET, HEAD, POST\r\n" : NULL;
    if (send_headers(fd, status, "text/html; charset=utf-8", body_len,
                     keep_alive, extra) != 0) {
        return 0;
    }
    if (!head_only) {
        if (send_all(fd, body, (size_t)body_len) != 0) {
            return 0;
        }
    }
    return body_len;
}

/* ETag forte a partir de inode, tamanho e mtime: muda se o arquivo
   for substituido ou editado. */
static void make_etag(const struct stat *st, char *out, size_t out_size)
{
    snprintf(out, out_size, "\"%lx-%lx-%lx\"",
             (unsigned long)st->st_ino, (unsigned long)st->st_size,
             (unsigned long)st->st_mtime);
}

static int etag_matches(const char *if_none_match, const char *etag)
{
    if (if_none_match == NULL || if_none_match[0] == '\0') return 0;
    if (strcmp(if_none_match, "*") == 0) return 1;
    /* lista separada por virgulas, comparacao fraca (ignora W/) */
    const char *p = if_none_match;
    while (*p != '\0') {
        while (*p == ' ' || *p == '\t' || *p == ',') p++;
        if (p[0] == 'W' && p[1] == '/') p += 2;
        size_t len = strcspn(p, ",");
        while (len > 0 && (p[len-1] == ' ' || p[len-1] == '\t')) len--;
        if (len == strlen(etag) && strncmp(p, etag, len) == 0) return 1;
        p += strcspn(p, ",");
    }
    return 0;
}

static int accepts_gzip(const char *accept_encoding)
{
    if (accept_encoding == NULL) return 0;
    const char *p = accept_encoding;
    while ((p = strcasestr(p, "gzip")) != NULL) {
        const char *after = p + 4;
        /* respeita gzip;q=0 */
        const char *semi = strchr(after, ';');
        const char *comma = strchr(after, ',');
        if (semi != NULL && (comma == NULL || semi < comma) &&
            strstr(semi, "q=0") != NULL &&
            (comma == NULL || strstr(semi, "q=0") < comma)) {
            p = after;
            continue;
        }
        return 1;
    }
    return 0;
}

static int is_compressible(const char *mime)
{
    return strncmp(mime, "text/", 5) == 0 ||
           strncmp(mime, "application/json", 16) == 0 ||
           strncmp(mime, "application/javascript", 22) == 0 ||
           strncmp(mime, "image/svg+xml", 13) == 0;
}

/* Comprime o arquivo inteiro em memoria com gzip. Retorna malloc'd e
   o tamanho em out_length, ou NULL se nao valer a pena ou falhar. */
static unsigned char *gzip_file(FILE *file, long size, size_t *out_length)
{
    if (size <= 0 || size > 16 * 1024 * 1024) return NULL;
    unsigned char *input = malloc((size_t)size);
    if (input == NULL) return NULL;
    if (fread(input, 1, (size_t)size, file) != (size_t)size) {
        free(input);
        return NULL;
    }
    uLong bound = compressBound((uLong)size) + 64;
    unsigned char *output = malloc(bound);
    if (output == NULL) { free(input); return NULL; }
    z_stream stream;
    memset(&stream, 0, sizeof(stream));
    stream.next_in = input;
    stream.avail_in = (uInt)size;
    stream.next_out = output;
    stream.avail_out = (uInt)bound;
    /* 31 = janela 15 + cabecalho gzip */
    if (deflateInit2(&stream, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 31, 8,
                     Z_DEFAULT_STRATEGY) != Z_OK) {
        free(input); free(output); return NULL;
    }
    int result = deflate(&stream, Z_FINISH);
    size_t produced = stream.total_out;
    deflateEnd(&stream);
    free(input);
    if (result != Z_STREAM_END || produced >= (size_t)size) {
        free(output);
        return NULL;
    }
    *out_length = produced;
    return output;
}

static long send_file(int fd, const char *file_path, int keep_alive,
                      int head_only, const char *if_none_match,
                      const char *accept_encoding, int *status_out)
{
    struct stat st;
    if (stat(file_path, &st) != 0 || !S_ISREG(st.st_mode)) {
        *status_out = 404;
        return send_error_page(fd, 404, keep_alive, head_only);
    }

    const char *mime = mime_type_for_path(file_path);
    int use_gzip = accepts_gzip(accept_encoding) && is_compressible(mime);

    char etag[96];
    make_etag(&st, etag, sizeof(etag));
    if (use_gzip) {
        /* variante comprimida tem ETag propria */
        size_t len = strlen(etag);
        if (len >= 2 && len + 4 < sizeof(etag)) {
            strcpy(etag + len - 1, "-gz\"");
        }
    }
    char extra[512];
    snprintf(extra, sizeof(extra),
             "ETag: %s\r\nCache-Control: public, max-age=0, must-revalidate\r\n"
             "Vary: Accept-Encoding\r\n%s",
             etag, use_gzip ? "Content-Encoding: gzip\r\n" : "");

    if (etag_matches(if_none_match, etag)) {
        *status_out = 304;
        if (send_headers(fd, 304, mime, 0, keep_alive, extra) != 0) {
            return 0;
        }
        return 0;
    }

    FILE *file = fopen(file_path, "rb");
    if (file == NULL) {
        *status_out = 404;
        return send_error_page(fd, 404, keep_alive, head_only);
    }

    if (use_gzip) {
        size_t compressed_length = 0;
        unsigned char *compressed = gzip_file(file, (long)st.st_size,
                                              &compressed_length);
        fclose(file);
        if (compressed != NULL) {
            *status_out = 200;
            if (send_headers(fd, 200, mime, (long)compressed_length,
                             keep_alive, extra) != 0) {
                free(compressed);
                return 0;
            }
            if (head_only) {
                free(compressed);
                return 0;
            }
            int ok = send_all(fd, compressed, compressed_length);
            free(compressed);
            return ok == 0 ? (long)compressed_length : 0;
        }
        /* gzip nao compensou: cai para o envio comum reabrindo */
        file = fopen(file_path, "rb");
        if (file == NULL) {
            *status_out = 404;
            return send_error_page(fd, 404, keep_alive, head_only);
        }
        snprintf(extra, sizeof(extra),
                 "ETag: %s\r\nCache-Control: public, max-age=0, must-revalidate\r\n"
                 "Vary: Accept-Encoding\r\n", etag);
    }

    *status_out = 200;
    if (send_headers(fd, 200, mime, (long)st.st_size, keep_alive,
                     extra) != 0) {
        fclose(file);
        return 0;
    }
    if (head_only) {
        fclose(file);
        return 0;
    }

    char buffer[FILE_BUFFER_SIZE];
    long total = 0;
    size_t read_bytes;
    while ((read_bytes = fread(buffer, 1, sizeof(buffer), file)) > 0) {
        if (send_all(fd, buffer, read_bytes) != 0) {
            break;
        }
        total += (long)read_bytes;
    }
    fclose(file);
    return total;
}

/* Resolve o caminho pedido dentro da raiz. Retorna o status HTTP:
   200 com full_path preenchido, 403 para tentativa de escapar da raiz
   e 404 para arquivo inexistente. A checagem com realpath tambem
   bloqueia links simbolicos que apontem para fora da raiz. */
static int resolve_path(const char *root_dir, const char *decoded_path,
                        char *full_path, size_t full_path_size)
{
    if (http_path_escapes_root(decoded_path)) {
        return 403;
    }

    char candidate[PATH_MAX];
    int written = snprintf(candidate, sizeof(candidate), "%s%s", root_dir,
                           decoded_path);
    if (written < 0 || (size_t)written >= sizeof(candidate)) {
        return 414;
    }

    struct stat st;
    if (stat(candidate, &st) == 0 && S_ISDIR(st.st_mode)) {
        size_t len = strlen(candidate);
        const char *index_name =
            (len > 0 && candidate[len - 1] == '/') ? "index.html"
                                                   : "/index.html";
        if (len + strlen(index_name) + 1 > sizeof(candidate)) {
            return 414;
        }
        strcat(candidate, index_name);
    }

    char root_real[PATH_MAX];
    char file_real[PATH_MAX];
    if (realpath(root_dir, root_real) == NULL) {
        return 500;
    }
    if (realpath(candidate, file_real) == NULL) {
        return 404;
    }
    size_t root_len = strlen(root_real);
    if (strncmp(file_real, root_real, root_len) != 0 ||
        (file_real[root_len] != '/' && file_real[root_len] != '\0')) {
        return 403;
    }
    if (strlen(file_real) + 1 > full_path_size) {
        return 414;
    }
    strcpy(full_path, file_real);
    return 200;
}

/* Buffer de leitura com sobra entre requisicoes (keep-alive e corpo que
   chega junto com os cabecalhos no mesmo recv). */
struct conn_buffer {
    char data[REQUEST_BUFFER_SIZE];
    size_t start;
    size_t length; /* bytes validos a partir de start */
};

/* Le ate o fim dos cabecalhos. Retorna bytes dos cabecalhos, 0 se o
   cliente fechou e -1 em erro ou cabecalho grande demais. Bytes apos
   os cabecalhos ficam no buffer como inicio do corpo. */
static ssize_t read_headers(int fd, struct conn_buffer *buf)
{
    for (;;) {
        /* procura o fim dos cabecalhos no que ja foi lido */
        if (buf->length >= 4) {
            for (size_t i = 0; i + 3 < buf->length; i++) {
                const char *p = buf->data + buf->start + i;
                if (p[0] == '\r' && p[1] == '\n' && p[2] == '\r' && p[3] == '\n') {
                    return (ssize_t)(i + 4);
                }
            }
        }
        if (buf->length >= 2) {
            for (size_t i = 0; i + 1 < buf->length; i++) {
                const char *p = buf->data + buf->start + i;
                if (p[0] == '\n' && p[1] == '\n') {
                    return (ssize_t)(i + 2);
                }
            }
        }
        if (buf->start > 0) {
            memmove(buf->data, buf->data + buf->start, buf->length);
            buf->start = 0;
        }
        if (buf->length + 1 >= sizeof(buf->data)) {
            return -1;
        }
        ssize_t received = recv(fd, buf->data + buf->length,
                                sizeof(buf->data) - buf->length - 1, 0);
        if (received < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (received == 0) {
            return buf->length > 0 ? -1 : 0;
        }
        buf->length += (size_t)received;
    }
}

static void consume(struct conn_buffer *buf, size_t count)
{
    buf->start += count;
    buf->length -= count;
    if (buf->length == 0) buf->start = 0;
}

/* Le exatamente count bytes do corpo, aproveitando a sobra do buffer.
   Retorna malloc'd (com NUL extra) ou NULL em erro. */
static char *read_body(int fd, struct conn_buffer *buf, size_t count)
{
    char *body = malloc(count + 1);
    if (body == NULL) return NULL;
    size_t done = 0;
    size_t from_buffer = buf->length < count ? buf->length : count;
    memcpy(body, buf->data + buf->start, from_buffer);
    consume(buf, from_buffer);
    done = from_buffer;
    while (done < count) {
        ssize_t received = recv(fd, body + done, count - done, 0);
        if (received < 0) {
            if (errno == EINTR) continue;
            free(body);
            return NULL;
        }
        if (received == 0) {
            free(body);
            return NULL;
        }
        done += (size_t)received;
    }
    body[count] = '\0';
    return body;
}

static long send_json(int fd, int status, int keep_alive, const char *json)
{
    size_t len = strlen(json);
    if (send_headers(fd, status, "application/json; charset=utf-8",
                     (long)len, keep_alive, NULL) != 0) {
        return 0;
    }
    if (send_all(fd, json, len) != 0) return 0;
    return (long)len;
}

/* Escapa texto para caber numa string JSON. Retorna malloc'd ou NULL. */
static char *json_escape(const char *text, size_t length)
{
    char *out = malloc(length * 6 + 1);
    if (out == NULL) return NULL;
    size_t written = 0;
    for (size_t i = 0; i < length; i++) {
        unsigned char c = (unsigned char)text[i];
        const char *replacement = NULL;
        char unicode[8];
        switch (c) {
        case '"': replacement = "\\\""; break;
        case '\\': replacement = "\\\\"; break;
        case '\n': replacement = "\\n"; break;
        case '\r': replacement = "\\r"; break;
        case '\t': replacement = "\\t"; break;
        default:
            if (c < 0x20) {
                snprintf(unicode, sizeof(unicode), "\\u%04x", c);
                replacement = unicode;
            }
            break;
        }
        if (replacement != NULL) {
            size_t rlen = strlen(replacement);
            memcpy(out + written, replacement, rlen);
            written += rlen;
        } else {
            out[written++] = (char)c;
        }
    }
    out[written] = '\0';
    return out;
}

/* Rotas de API simples. Retorna 1 se o caminho e de API (resposta ja
   enviada e status preenchido), 0 se nao for. */
static int handle_api(int fd, const struct http_request *request,
                      const char *body, size_t body_length, int *status_out)
{
    if (strncmp(request->path, "/api/", 5) != 0 &&
        strcmp(request->path, "/api") != 0) {
        return 0;
    }
    int keep_alive = request->keep_alive;
    if (strcmp(request->path, "/api/status") == 0) {
        if (strcmp(request->method, "GET") != 0) {
            *status_out = 405;
            send_json(fd, 405, keep_alive, "{\"erro\":\"metodo nao permitido\"}\n");
            return 1;
        }
        *status_out = 200;
        send_json(fd, 200, keep_alive, "{\"status\":\"ok\",\"servidor\":\"servidor-http-c\"}\n");
        return 1;
    }
    if (strcmp(request->path, "/api/echo") == 0) {
        if (strcmp(request->method, "POST") != 0) {
            *status_out = 405;
            send_json(fd, 405, keep_alive, "{\"erro\":\"use POST\"}\n");
            return 1;
        }
        char *escaped = json_escape(body != NULL ? body : "", body_length);
        if (escaped == NULL) {
            *status_out = 500;
            send_json(fd, 500, keep_alive, "{\"erro\":\"sem memoria\"}\n");
            return 1;
        }
        size_t json_size = strlen(escaped) + 128;
        char *json = malloc(json_size);
        if (json == NULL) {
            free(escaped);
            *status_out = 500;
            send_json(fd, 500, keep_alive, "{\"erro\":\"sem memoria\"}\n");
            return 1;
        }
        snprintf(json, json_size, "{\"bytes\":%zu,\"conteudo\":\"%s\"}\n",
                 body_length, escaped);
        free(escaped);
        *status_out = 200;
        send_json(fd, 200, keep_alive, json);
        free(json);
        return 1;
    }
    *status_out = 404;
    send_json(fd, 404, keep_alive, "{\"erro\":\"rota nao encontrada\"}\n");
    return 1;
}

static void handle_connection(int client_fd, const char *root_dir,
                              const char *client_ip)
{
    struct timeval timeout;
    timeout.tv_sec = KEEP_ALIVE_TIMEOUT_SEC;
    timeout.tv_usec = 0;
    setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

    struct conn_buffer buf;
    memset(&buf, 0, sizeof(buf));

    for (;;) {
        ssize_t header_bytes = read_headers(client_fd, &buf);
        if (header_bytes <= 0) {
            break;
        }
        /* copia os cabecalhos para parsear sem tocar na sobra */
        char header_text[REQUEST_BUFFER_SIZE];
        memcpy(header_text, buf.data + buf.start, (size_t)header_bytes);
        header_text[header_bytes] = '\0';
        consume(&buf, (size_t)header_bytes);

        struct http_request request;
        if (http_parse_request(header_text, &request) != 0) {
            struct http_request fallback;
            memset(&fallback, 0, sizeof(fallback));
            strcpy(fallback.method, "-");
            strcpy(fallback.raw_target, "-");
            strcpy(fallback.version, "-");
            long sent = send_error_page(client_fd, 400, 0, 0);
            log_request(client_ip, &fallback, 400, sent);
            break;
        }

        if (request.content_length > MAX_BODY_SIZE) {
            long sent = send_error_page(client_fd, 413, 0, 0);
            log_request(client_ip, &request, 413, sent);
            break;
        }

        /* Le o corpo sempre que houver, para qualquer metodo, assim a
           conexao continua sincronizada para a proxima requisicao. */
        char *body = NULL;
        size_t body_length = 0;
        if (request.content_length > 0) {
            body_length = (size_t)request.content_length;
            body = read_body(client_fd, &buf, body_length);
            if (body == NULL) {
                break;
            }
        }

        int head_only = (strcmp(request.method, "HEAD") == 0);
        int status;
        long bytes_sent = 0;

        if (handle_api(client_fd, &request, body, body_length, &status)) {
            bytes_sent = 0;
        } else if (strcmp(request.method, "GET") != 0 && !head_only) {
            status = 405;
            bytes_sent = send_error_page(client_fd, status,
                                         request.keep_alive, 0);
        } else {
            char full_path[PATH_MAX];
            int resolved = resolve_path(root_dir, request.path, full_path,
                                        sizeof(full_path));
            if (resolved != 200) {
                status = resolved;
                bytes_sent = send_error_page(client_fd, status,
                                             request.keep_alive, head_only);
            } else {
                bytes_sent = send_file(client_fd, full_path,
                                       request.keep_alive, head_only,
                                       request.if_none_match,
                                       request.accept_encoding, &status);
            }
        }
        free(body);
        log_request(client_ip, &request, status, bytes_sent);

        if (!request.keep_alive) {
            break;
        }
    }
}

int server_run(const struct server_config *config)
{
    struct stat st;
    if (stat(config->root_dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
        fprintf(stderr, "Erro: pasta raiz '%s' nao existe ou nao e um diretorio.\n",
                config->root_dir);
        return 1;
    }

    struct sigaction stop_action;
    memset(&stop_action, 0, sizeof(stop_action));
    stop_action.sa_handler = handle_stop_signal;
    sigemptyset(&stop_action.sa_mask);
    sigaction(SIGINT, &stop_action, NULL);
    sigaction(SIGTERM, &stop_action, NULL);

    struct sigaction child_action;
    memset(&child_action, 0, sizeof(child_action));
    child_action.sa_handler = handle_child_signal;
    sigemptyset(&child_action.sa_mask);
    child_action.sa_flags = SA_RESTART | SA_NOCLDSTOP;
    sigaction(SIGCHLD, &child_action, NULL);

    signal(SIGPIPE, SIG_IGN);

    int server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd < 0) {
        perror("socket");
        return 1;
    }

    int reuse = 1;
    setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    struct sockaddr_in address;
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    address.sin_port = htons((unsigned short)config->port);

    if (bind(server_fd, (struct sockaddr *)&address, sizeof(address)) != 0) {
        perror("bind");
        close(server_fd);
        return 1;
    }
    if (listen(server_fd, BACKLOG) != 0) {
        perror("listen");
        close(server_fd);
        return 1;
    }

    printf("Servidor HTTP ouvindo em http://localhost:%d/ (raiz: %s)\n",
           config->port, config->root_dir);
    printf("Pressione Ctrl+C para encerrar.\n");
    fflush(stdout);

    while (!g_stop) {
        fd_set read_fds;
        FD_ZERO(&read_fds);
        FD_SET(server_fd, &read_fds);
        struct timeval timeout;
        timeout.tv_sec = 1;
        timeout.tv_usec = 0;

        int ready = select(server_fd + 1, &read_fds, NULL, NULL, &timeout);
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("select");
            break;
        }
        if (ready == 0) {
            continue;
        }

        struct sockaddr_in client_address;
        socklen_t client_len = sizeof(client_address);
        int client_fd = accept(server_fd, (struct sockaddr *)&client_address,
                               &client_len);
        if (client_fd < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("accept");
            continue;
        }

        char client_ip[INET_ADDRSTRLEN] = "desconhecido";
        inet_ntop(AF_INET, &client_address.sin_addr, client_ip,
                  sizeof(client_ip));

        pid_t pid = fork();
        if (pid == 0) {
            /* Processo filho: atende esta conexao e encerra. */
            close(server_fd);
            signal(SIGINT, SIG_DFL);
            signal(SIGTERM, SIG_DFL);
            handle_connection(client_fd, config->root_dir, client_ip);
            close(client_fd);
            _exit(0);
        }
        close(client_fd);
        if (pid < 0) {
            perror("fork");
        }
    }

    printf("\nEncerrando servidor...\n");
    close(server_fd);
    return 0;
}
