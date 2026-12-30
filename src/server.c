#include "server.h"

#include "http.h"
#include "mime.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>
#include <openssl/err.h>
#include <openssl/ssl.h>

#define BACKLOG 128
#define REQUEST_BUFFER_SIZE 16384
#define FILE_BUFFER_SIZE 16384
#define MAX_BODY_SIZE 65536
#define MAX_GZIP_SIZE (16 * 1024 * 1024)

/* Prazos em segundos. Sem eles, um cliente que abre a conexão e não
   fala nada (ou pinga um byte por vez) prende uma thread do pool
   para sempre e trava até o encerramento do servidor. */
#define HANDSHAKE_TIMEOUT_SEC 5.0  /* handshake TLS inteiro */
#define IDLE_TIMEOUT_SEC 5.0       /* espera pela próxima requisição */
#define HEADER_DEADLINE_SEC 10.0   /* cabeçalhos inteiros, do 1º byte */
#define BODY_DEADLINE_SEC 10.0     /* corpo inteiro */
#define SEND_TIMEOUT_SEC 10.0      /* cada envio */
#define REJECT_TIMEOUT_SEC 2.0     /* resposta 503 com a fila cheia */

static volatile sig_atomic_t g_stop = 0;

/* Uma conexão atendida: o socket e, em HTTPS, a sessão TLS. */
struct connection {
    int fd;
    SSL *ssl; /* NULL em HTTP puro */
};

static double monotonic_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void set_socket_timeouts(int fd, double recv_sec, double send_sec)
{
    struct timeval tv;
    if (recv_sec >= 0) {
        tv.tv_sec = (time_t)recv_sec;
        tv.tv_usec = (suseconds_t)((recv_sec - (double)tv.tv_sec) * 1e6);
        if (tv.tv_sec == 0 && tv.tv_usec == 0) tv.tv_usec = 1000;
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    }
    if (send_sec >= 0) {
        tv.tv_sec = (time_t)send_sec;
        tv.tv_usec = (suseconds_t)((send_sec - (double)tv.tv_sec) * 1e6);
        if (tv.tv_sec == 0 && tv.tv_usec == 0) tv.tv_usec = 1000;
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    }
}

static ssize_t conn_recv(struct connection *conn, void *data, size_t length)
{
    if (conn->ssl != NULL) {
        int received = SSL_read(conn->ssl, data, (int)length);
        if (received > 0) {
            return received;
        }
        int error = SSL_get_error(conn->ssl, received);
        if (error == SSL_ERROR_ZERO_RETURN) {
            return 0;
        }
        if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE) {
            errno = EAGAIN; /* timeout do socket por baixo do TLS */
        }
        return -1;
    }
    return recv(conn->fd, data, length, 0);
}

static ssize_t conn_send(struct connection *conn, const void *data,
                         size_t length)
{
    if (conn->ssl != NULL) {
        int sent = SSL_write(conn->ssl, data, (int)length);
        if (sent > 0) {
            return sent;
        }
        int error = SSL_get_error(conn->ssl, sent);
        if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE) {
            errno = EAGAIN;
        }
        return -1;
    }
    return send(conn->fd, data, length, 0);
}

/* Handshake TLS com prazo absoluto: o socket fica não bloqueante e
   o SSL_accept é retomado com select pelo tempo que resta até o
   deadline. Com timeout por leitura (SO_RCVTIMEO), um cliente
   pingando um byte por vez renovava a espera a cada byte e segurava
   a thread além do prazo; aqui o relógio não reinicia. Ao terminar
   (sucesso ou falha), o socket volta a ser bloqueante, como o resto
   do atendimento espera. Retorna 0 em sucesso, -1 em falha/timeout. */
static int tls_accept(struct connection *conn, double timeout_sec)
{
    int flags = fcntl(conn->fd, F_GETFL, 0);
    if (flags < 0 ||
        fcntl(conn->fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        return -1;
    }
    double deadline = monotonic_now() + timeout_sec;
    int result = -1;
    for (;;) {
        int accepted = SSL_accept(conn->ssl);
        if (accepted == 1) {
            result = 0;
            break;
        }
        int error = SSL_get_error(conn->ssl, accepted);
        if (error != SSL_ERROR_WANT_READ &&
            error != SSL_ERROR_WANT_WRITE) {
            break;
        }
        double wait = deadline - monotonic_now();
        if (wait <= 0) {
            break;
        }
        fd_set read_fds, write_fds;
        FD_ZERO(&read_fds);
        FD_ZERO(&write_fds);
        if (error == SSL_ERROR_WANT_READ) {
            FD_SET(conn->fd, &read_fds);
        } else {
            FD_SET(conn->fd, &write_fds);
        }
        struct timeval tv;
        tv.tv_sec = (time_t)wait;
        tv.tv_usec = (suseconds_t)((wait - (double)tv.tv_sec) * 1e6);
        if (tv.tv_sec == 0 && tv.tv_usec == 0) tv.tv_usec = 1000;
        int ready = select(conn->fd + 1, &read_fds, &write_fds, NULL, &tv);
        if (ready < 0) {
            if (errno == EINTR && !g_stop) {
                continue;
            }
            break;
        }
        if (ready == 0) {
            break; /* deadline absoluto vencido */
        }
    }
    fcntl(conn->fd, F_SETFL, flags);
    return result;
}

static void handle_stop_signal(int signo)
{
    (void)signo;
    g_stop = 1;
}

/* Escapa o que não for ASCII imprimível (e aspas e barra invertida)
   como \xNN, para um alvo com bytes de controle não forjar linhas
   de log nem sequências de terminal. */
static void sanitize_for_log(char *dst, size_t dst_size, const char *src)
{
    static const char hex[] = "0123456789abcdef";
    size_t written = 0;
    for (size_t i = 0; src[i] != '\0'; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c >= 0x21 && c <= 0x7e && c != '"' && c != '\\') {
            if (written + 1 >= dst_size) break;
            dst[written++] = (char)c;
        } else {
            if (written + 4 >= dst_size) break;
            dst[written++] = '\\';
            dst[written++] = 'x';
            dst[written++] = hex[c >> 4];
            dst[written++] = hex[c & 0x0f];
        }
    }
    dst[written] = '\0';
}

static void log_request(const char *client_ip, const struct http_request *req,
                        int status, long bytes_sent)
{
    char timestamp[32];
    time_t now = time(NULL);
    struct tm tm_info;
    localtime_r(&now, &tm_info);
    strftime(timestamp, sizeof(timestamp), "%Y-%m-%d %H:%M:%S", &tm_info);
    char ip[128], method[128], target[4096], version[128];
    sanitize_for_log(ip, sizeof(ip), client_ip);
    sanitize_for_log(method, sizeof(method), req->method);
    sanitize_for_log(target, sizeof(target), req->raw_target);
    sanitize_for_log(version, sizeof(version), req->version);
    printf("[%s] %s \"%s %s %s\" %d %ld\n", timestamp, ip,
           method, target, version, status, bytes_sent);
    fflush(stdout);
}

/* Envia todos os bytes, lidando com escritas parciais e EINTR. */
static int send_all(struct connection *conn, const void *data, size_t length)
{
    const char *p = (const char *)data;
    while (length > 0) {
        ssize_t sent = conn_send(conn, p, length);
        if (sent < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (sent == 0) {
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

/* Envia os cabeçalhos de resposta, incluindo os de segurança.
   content_length negativo omite o Content-Length (resposta 304).
   extra_header pode ser NULL. */
static int send_headers(struct connection *conn, int status,
                        const char *content_type, long content_length,
                        int keep_alive, const char *extra_header)
{
    char date[64];
    format_http_date(date, sizeof(date));

    char length_line[64] = "";
    if (content_length >= 0) {
        snprintf(length_line, sizeof(length_line),
                 "Content-Length: %ld\r\n", content_length);
    }
    char headers[2048];
    int written = snprintf(
        headers, sizeof(headers),
        "HTTP/1.1 %d %s\r\n"
        "Date: %s\r\n"
        "Server: servidor-http-c\r\n"
        "Content-Type: %s\r\n"
        "%s"
        "Connection: %s\r\n"
        "X-Content-Type-Options: nosniff\r\n"
        "X-Frame-Options: DENY\r\n"
        "Referrer-Policy: no-referrer\r\n"
        "Content-Security-Policy: default-src 'self'; base-uri 'none'; "
        "frame-ancestors 'none'\r\n"
        "%s"
        "%s"
        "\r\n",
        status, http_status_text(status), date, content_type, length_line,
        keep_alive ? "keep-alive" : "close",
        conn->ssl != NULL
            ? "Strict-Transport-Security: max-age=31536000\r\n"
            : "",
        extra_header != NULL ? extra_header : "");
    if (written < 0 || (size_t)written >= sizeof(headers)) {
        return -1;
    }
    return send_all(conn, headers, (size_t)written);
}

/* Página de erro simples, no mesmo espírito visual da página
   inicial. Retorna os bytes do corpo, ou -1 se o envio falhou e a
   conexão não pode continuar. Com head_only, manda só os
   cabeçalhos, como manda o método HEAD. */
static long send_error_page(struct connection *conn, int status,
                            int keep_alive, int head_only)
{
    char body[1024];
    int body_len = snprintf(
        body, sizeof(body),
        "<!DOCTYPE html>\n<html lang=\"pt-BR\">\n<head>\n"
        "<meta charset=\"utf-8\">\n<title>%d %s</title>\n"
        "<link rel=\"stylesheet\" href=\"/style.css\">\n</head>\n"
        "<body><main class=\"card\">\n<h1>%d</h1>\n<p>%s</p>\n"
        "<p><a href=\"/\">Voltar para a página inicial</a></p>\n"
        "</main></body>\n</html>\n",
        status, http_status_text(status), status, http_status_text(status));
    if (body_len < 0 || (size_t)body_len >= sizeof(body)) {
        return -1;
    }
    const char *extra = NULL;
    if (status == 405) {
        extra = "Allow: GET, HEAD, POST\r\n";
    } else if (status == 503) {
        extra = "Retry-After: 1\r\n";
    }
    if (send_headers(conn, status, "text/html; charset=utf-8", body_len,
                     keep_alive, extra) != 0) {
        return -1;
    }
    if (!head_only && send_all(conn, body, (size_t)body_len) != 0) {
        return -1;
    }
    return body_len;
}

/* ETag forte a partir de inode, tamanho e mtime: muda se o arquivo
   for substituído ou editado. */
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
    /* lista separada por vírgulas, comparação fraca (ignora W/) */
    const char *p = if_none_match;
    while (*p != '\0') {
        while (*p == ' ' || *p == '\t' || *p == ',') p++;
        if (p[0] == 'W' && p[1] == '/') p += 2;
        size_t len = strcspn(p, ",");
        while (len > 0 && (p[len - 1] == ' ' || p[len - 1] == '\t')) len--;
        if (len == strlen(etag) && strncmp(p, etag, len) == 0) return 1;
        p += strcspn(p, ",");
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

/* Comprime um buffer em memória com gzip. Retorna malloc'd e o
   tamanho em out_length, ou NULL se não valer a pena ou falhar. */
static unsigned char *gzip_buffer(const unsigned char *input, size_t size,
                                  size_t *out_length)
{
    uLong bound = compressBound((uLong)size) + 64;
    unsigned char *output = malloc(bound);
    if (output == NULL) return NULL;
    z_stream stream;
    memset(&stream, 0, sizeof(stream));
    stream.next_in = (Bytef *)input;
    stream.avail_in = (uInt)size;
    stream.next_out = output;
    stream.avail_out = (uInt)bound;
    /* 31 = janela 15 + cabeçalho gzip */
    if (deflateInit2(&stream, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 31, 8,
                     Z_DEFAULT_STRATEGY) != Z_OK) {
        free(output);
        return NULL;
    }
    int result = deflate(&stream, Z_FINISH);
    size_t produced = stream.total_out;
    deflateEnd(&stream);
    if (result != Z_STREAM_END || produced >= size) {
        free(output);
        return NULL;
    }
    *out_length = produced;
    return output;
}

/* Lê exatamente size bytes do arquivo aberto. Se o arquivo encolher
   no meio, retorna NULL: melhor um erro limpo antes de prometer um
   Content-Length do que um corpo truncado. Se ele crescer, lemos só
   o tamanho combinado, e o Content-Length continua exato. */
static unsigned char *read_file_exact(int fd, size_t size)
{
    unsigned char *buffer = malloc(size > 0 ? size : 1);
    if (buffer == NULL) return NULL;
    size_t done = 0;
    while (done < size) {
        ssize_t received = read(fd, buffer + done, size - done);
        if (received < 0) {
            if (errno == EINTR) continue;
            free(buffer);
            return NULL;
        }
        if (received == 0) {
            free(buffer);
            return NULL;
        }
        done += (size_t)received;
    }
    return buffer;
}

/* Envia um arquivo. Retorna os bytes do corpo, ou -1 se a conexão
   quebrou no meio (quem chama fecha, sem reaproveitar). O tamanho
   vem do fstat do arquivo já aberto, e o envio é limitado a ele:
   arquivo que muda durante o download não quebra o Content-Length
   nem dessincroniza a próxima resposta do keep-alive. */
static long send_file(struct connection *conn, const char *file_path,
                      int keep_alive, int head_only,
                      const char *if_none_match,
                      const char *accept_encoding, int *status_out)
{
    int fd = open(file_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        *status_out = (errno == EACCES) ? 403 : 404;
        return send_error_page(conn, *status_out, keep_alive, head_only);
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        *status_out = 404;
        return send_error_page(conn, 404, keep_alive, head_only);
    }

    const char *mime = mime_type_for_path(file_path);
    long size = (long)st.st_size;
    int want_gzip = http_accepts_gzip(accept_encoding) &&
                    is_compressible(mime) && size > 0 &&
                    size <= MAX_GZIP_SIZE;

    char etag[96];
    make_etag(&st, etag, sizeof(etag));

    if (want_gzip) {
        /* A variante (com ou sem gzip) só é decidida depois de
           comprimir de verdade: ETag, Content-Encoding e
           Content-Length sempre descrevem o que foi enviado. */
        unsigned char *content = read_file_exact(fd, (size_t)size);
        close(fd);
        if (content == NULL) {
            *status_out = 500;
            return send_error_page(conn, 500, keep_alive, head_only);
        }
        size_t compressed_length = 0;
        unsigned char *compressed =
            gzip_buffer(content, (size_t)size, &compressed_length);
        if (compressed != NULL) {
            size_t len = strlen(etag);
            if (len >= 2 && len + 4 < sizeof(etag)) {
                strcpy(etag + len - 1, "-gz\"");
            }
            char extra[512];
            snprintf(extra, sizeof(extra),
                     "ETag: %s\r\n"
                     "Cache-Control: public, max-age=0, must-revalidate\r\n"
                     "Vary: Accept-Encoding\r\n"
                     "Content-Encoding: gzip\r\n",
                     etag);
            free(content);
            if (etag_matches(if_none_match, etag)) {
                free(compressed);
                *status_out = 304;
                return send_headers(conn, 304, mime, -1, keep_alive,
                                    extra) == 0
                           ? 0
                           : -1;
            }
            *status_out = 200;
            if (send_headers(conn, 200, mime, (long)compressed_length,
                             keep_alive, extra) != 0) {
                free(compressed);
                return -1;
            }
            if (head_only) {
                free(compressed);
                return 0;
            }
            int ok = send_all(conn, compressed, compressed_length);
            free(compressed);
            return ok == 0 ? (long)compressed_length : -1;
        }
        /* Gzip não compensou: envia o conteúdo puro que já está em
           memória, com a ETag comum e sem Content-Encoding. */
        char extra[512];
        snprintf(extra, sizeof(extra),
                 "ETag: %s\r\n"
                 "Cache-Control: public, max-age=0, must-revalidate\r\n"
                 "Vary: Accept-Encoding\r\n",
                 etag);
        if (etag_matches(if_none_match, etag)) {
            free(content);
            *status_out = 304;
            return send_headers(conn, 304, mime, -1, keep_alive, extra) == 0
                       ? 0
                       : -1;
        }
        *status_out = 200;
        if (send_headers(conn, 200, mime, size, keep_alive, extra) != 0) {
            free(content);
            return -1;
        }
        if (head_only) {
            free(content);
            return 0;
        }
        int ok = send_all(conn, content, (size_t)size);
        free(content);
        return ok == 0 ? size : -1;
    }

    char extra[512];
    snprintf(extra, sizeof(extra),
             "ETag: %s\r\n"
             "Cache-Control: public, max-age=0, must-revalidate\r\n"
             "Vary: Accept-Encoding\r\n",
             etag);
    if (etag_matches(if_none_match, etag)) {
        close(fd);
        *status_out = 304;
        return send_headers(conn, 304, mime, -1, keep_alive, extra) == 0
                   ? 0
                   : -1;
    }

    *status_out = 200;
    if (send_headers(conn, 200, mime, size, keep_alive, extra) != 0) {
        close(fd);
        return -1;
    }
    if (head_only) {
        close(fd);
        return 0;
    }

    /* Transmite exatamente size bytes: nem um a mais se o arquivo
       crescer, e se ele encolher a conexão é fechada para o cliente
       perceber o truncamento em vez de esperar o resto. */
    char buffer[FILE_BUFFER_SIZE];
    long remaining = size;
    long total = 0;
    while (remaining > 0) {
        size_t want = remaining < (long)sizeof(buffer)
                          ? (size_t)remaining
                          : sizeof(buffer);
        ssize_t received = read(fd, buffer, want);
        if (received < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return -1;
        }
        if (received == 0) {
            close(fd);
            return -1;
        }
        if (send_all(conn, buffer, (size_t)received) != 0) {
            close(fd);
            return -1;
        }
        remaining -= received;
        total += received;
    }
    close(fd);
    return total;
}

/* Algum componente do caminho começa com ponto? Arquivos ocultos
   (.env, .git, ...) nunca são servidos; a exceção é .well-known,
   que existe justamente para ser público. */
static int has_dotfile_component(const char *path)
{
    const char *p = path;
    while (*p != '\0') {
        while (*p == '/') p++;
        const char *start = p;
        while (*p != '\0' && *p != '/') p++;
        size_t len = (size_t)(p - start);
        if (len > 1 && start[0] == '.' &&
            !(len == 11 && strncmp(start, ".well-known", 11) == 0)) {
            return 1;
        }
    }
    return 0;
}

/* Resolve o caminho pedido dentro da raiz. Retorna o status HTTP:
   200 com full_path preenchido, 403 para tentativa de escapar da
   raiz, 404 para arquivo inexistente ou oculto e 414 para caminho
   longo demais. A checagem com realpath também bloqueia links
   simbólicos que apontem para fora da raiz. */
static int resolve_path(const char *root_dir, const char *decoded_path,
                        char *full_path, size_t full_path_size)
{
    if (http_path_escapes_root(decoded_path)) {
        return 403;
    }
    if (has_dotfile_component(decoded_path)) {
        return 404; /* não confirma nem que o arquivo existe */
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
    /* Um link simbólico dentro da raiz também não pode apontar para
       um arquivo oculto dentro dela. */
    if (has_dotfile_component(file_real + root_len)) {
        return 404;
    }
    if (strlen(file_real) + 1 > full_path_size) {
        return 414;
    }
    strcpy(full_path, file_real);
    return 200;
}

/* Buffer de leitura com sobra entre requisições (keep-alive e corpo
   que chega junto com os cabeçalhos no mesmo recv). */
struct conn_buffer {
    char data[REQUEST_BUFFER_SIZE];
    size_t start;
    size_t length; /* bytes válidos a partir de start */
};

/* Lê até o fim dos cabeçalhos. Retorna os bytes dos cabeçalhos, 0 se
   o cliente fechou sem mandar nada, -1 em erro ou timeout, -2 se os
   cabeçalhos são inválidos (LF ou CR soltos) e -3 se forem grandes
   demais. Bytes após os cabeçalhos ficam no buffer como início do
   corpo. O prazo total vale do primeiro byte: pingar um byte por
   vez não segura a thread. */
static ssize_t read_headers(struct connection *conn, struct conn_buffer *buf)
{
    double deadline = 0; /* 0 = ainda esperando o primeiro byte */
    if (buf->length > 0) {
        deadline = monotonic_now() + HEADER_DEADLINE_SEC;
    }
    for (;;) {
        const char *data = buf->data + buf->start;
        /* Procura o fim dos cabeçalhos e valida os fins de linha do
           que já foi lido. */
        for (size_t i = 0; i < buf->length; i++) {
            if (data[i] == '\n' && (i == 0 || data[i - 1] != '\r')) {
                return -2;
            }
            if (data[i] == '\r' && i + 1 < buf->length &&
                data[i + 1] != '\n') {
                return -2;
            }
            if (i + 3 < buf->length && data[i] == '\r' &&
                data[i + 1] == '\n' && data[i + 2] == '\r' &&
                data[i + 3] == '\n') {
                return (ssize_t)(i + 4);
            }
        }
        if (buf->start > 0) {
            memmove(buf->data, buf->data + buf->start, buf->length);
            buf->start = 0;
        }
        if (buf->length + 1 >= sizeof(buf->data)) {
            return -3;
        }
        double wait = IDLE_TIMEOUT_SEC;
        if (deadline > 0) {
            wait = deadline - monotonic_now();
            if (wait <= 0) {
                return -1;
            }
        }
        set_socket_timeouts(conn->fd, wait, -1);
        ssize_t received = conn_recv(conn, buf->data + buf->length,
                                     sizeof(buf->data) - buf->length - 1);
        if (received < 0) {
            if (errno == EINTR && !g_stop) continue;
            return -1;
        }
        if (received == 0) {
            return buf->length > 0 ? -1 : 0;
        }
        if (deadline == 0) {
            deadline = monotonic_now() + HEADER_DEADLINE_SEC;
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

/* Lê exatamente count bytes do corpo, aproveitando a sobra do
   buffer, dentro de um prazo total. Retorna malloc'd (com NUL
   extra) ou NULL em erro. */
static char *read_body(struct connection *conn, struct conn_buffer *buf,
                       size_t count)
{
    char *body = malloc(count + 1);
    if (body == NULL) return NULL;
    size_t done = 0;
    size_t from_buffer = buf->length < count ? buf->length : count;
    memcpy(body, buf->data + buf->start, from_buffer);
    consume(buf, from_buffer);
    done = from_buffer;
    double deadline = monotonic_now() + BODY_DEADLINE_SEC;
    while (done < count) {
        double wait = deadline - monotonic_now();
        if (wait <= 0) {
            free(body);
            return NULL;
        }
        set_socket_timeouts(conn->fd, wait, -1);
        ssize_t received = conn_recv(conn, body + done, count - done);
        if (received < 0) {
            if (errno == EINTR && !g_stop) continue;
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

static long send_json(struct connection *conn, int status, int keep_alive,
                      int head_only, const char *json)
{
    size_t len = strlen(json);
    if (send_headers(conn, status, "application/json; charset=utf-8",
                     (long)len, keep_alive, NULL) != 0) {
        return -1;
    }
    if (!head_only && send_all(conn, json, len) != 0) return -1;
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

/* Rotas de API simples. Retorna 1 se o caminho é de API (resposta já
   enviada, status e bytes preenchidos), 0 se não for. */
static int handle_api(struct connection *conn,
                      const struct http_request *request, const char *body,
                      size_t body_length, int head_only, int *status_out,
                      long *bytes_out)
{
    if (strncmp(request->path, "/api/", 5) != 0 &&
        strcmp(request->path, "/api") != 0) {
        return 0;
    }
    int keep_alive = request->keep_alive;
    if (strcmp(request->path, "/api/status") == 0) {
        if (strcmp(request->method, "GET") != 0) {
            *status_out = 405;
            *bytes_out = send_json(conn, 405, keep_alive, head_only,
                                   "{\"erro\":\"método não permitido\"}\n");
            return 1;
        }
        *status_out = 200;
        *bytes_out = send_json(
            conn, 200, keep_alive, head_only,
            "{\"status\":\"ok\",\"servidor\":\"servidor-http-c\"}\n");
        return 1;
    }
    if (strcmp(request->path, "/api/echo") == 0) {
        if (strcmp(request->method, "POST") != 0) {
            *status_out = 405;
            *bytes_out = send_json(conn, 405, keep_alive, head_only,
                                   "{\"erro\":\"use POST\"}\n");
            return 1;
        }
        char *escaped = json_escape(body != NULL ? body : "", body_length);
        if (escaped == NULL) {
            *status_out = 500;
            *bytes_out = send_json(conn, 500, keep_alive, head_only,
                                   "{\"erro\":\"sem memória\"}\n");
            return 1;
        }
        size_t json_size = strlen(escaped) + 128;
        char *json = malloc(json_size);
        if (json == NULL) {
            free(escaped);
            *status_out = 500;
            *bytes_out = send_json(conn, 500, keep_alive, head_only,
                                   "{\"erro\":\"sem memória\"}\n");
            return 1;
        }
        snprintf(json, json_size, "{\"bytes\":%zu,\"conteudo\":\"%s\"}\n",
                 body_length, escaped);
        free(escaped);
        *status_out = 200;
        *bytes_out = send_json(conn, 200, keep_alive, head_only, json);
        free(json);
        return 1;
    }
    *status_out = 404;
    *bytes_out = send_json(conn, 404, keep_alive, head_only,
                           "{\"erro\":\"rota não encontrada\"}\n");
    return 1;
}


/* Fecha sem RST: manda o FIN e drena o que o cliente já tinha
   enviado (por exemplo o pedido que acompanhou a recusa 503).
   Fechar um socket com dados não lidos no kernel gera RST, e o RST
   pode destruir a resposta que acabamos de enviar antes de o
   cliente lê-la. A drenagem tem prazo e teto curtos. */
static void graceful_close(struct connection *conn)
{
    shutdown(conn->fd, SHUT_WR);
    set_socket_timeouts(conn->fd, 0.5, -1);
    char drain[4096];
    size_t total = 0;
    while (total < 262144) {
        ssize_t received = recv(conn->fd, drain, sizeof(drain), 0);
        if (received <= 0) {
            break;
        }
        total += (size_t)received;
    }
}

static void handle_connection(int client_fd, const char *root_dir,
                              const char *client_ip, SSL_CTX *ssl_ctx)
{
    struct connection conn;
    conn.fd = client_fd;
    conn.ssl = NULL;
    /* O handshake tem prazo absoluto (tls_accept): cliente que
       conecta e não fala TLS, ou pinga um byte por vez, não prende
       a thread nem trava o encerramento. */
    set_socket_timeouts(client_fd, HANDSHAKE_TIMEOUT_SEC, SEND_TIMEOUT_SEC);
    if (ssl_ctx != NULL) {
        conn.ssl = SSL_new(ssl_ctx);
        if (conn.ssl == NULL) return;
        if (SSL_set_fd(conn.ssl, client_fd) != 1 ||
            tls_accept(&conn, HANDSHAKE_TIMEOUT_SEC) != 0) {
            SSL_free(conn.ssl);
            return;
        }
    }

    struct conn_buffer buf;
    memset(&buf, 0, sizeof(buf));
    int close_gracefully = 0;

    for (;;) {
        if (g_stop) {
            break;
        }
        ssize_t header_bytes = read_headers(&conn, &buf);
        if (header_bytes == -2 || header_bytes == -3) {
            int status = header_bytes == -2 ? 400 : 431;
            struct http_request fallback;
            memset(&fallback, 0, sizeof(fallback));
            strcpy(fallback.method, "-");
            strcpy(fallback.raw_target, "-");
            strcpy(fallback.version, "-");
            long sent = send_error_page(&conn, status, 0, 0);
            log_request(client_ip, &fallback, status,
                        sent < 0 ? 0 : sent);
            close_gracefully = 1;
            break;
        }
        if (header_bytes <= 0) {
            break;
        }
        /* Copia os cabeçalhos para parsear sem tocar na sobra. */
        char header_text[REQUEST_BUFFER_SIZE];
        memcpy(header_text, buf.data + buf.start, (size_t)header_bytes);
        header_text[header_bytes] = '\0';
        consume(&buf, (size_t)header_bytes);

        struct http_request request;
        int parsed = http_parse_request(header_text, &request);
        if (parsed != HTTP_PARSE_OK) {
            int status = 400;
            if (parsed == HTTP_PARSE_URI_TOO_LONG) status = 414;
            if (parsed == HTTP_PARSE_VERSION_NOT_SUPPORTED) status = 505;
            if (parsed == HTTP_PARSE_HEADERS_TOO_LARGE) status = 431;
            struct http_request fallback;
            memset(&fallback, 0, sizeof(fallback));
            strcpy(fallback.method, "-");
            strcpy(fallback.raw_target, "-");
            strcpy(fallback.version, "-");
            long sent = send_error_page(&conn, status, 0, 0);
            log_request(client_ip, &fallback, status,
                        sent < 0 ? 0 : sent);
            close_gracefully = 1;
            break;
        }

        int head_only = (strcmp(request.method, "HEAD") == 0);

        if (request.transfer_encoding) {
            /* Corpo em chunked (ou outra codificação de transferência)
               não é implementado: responde 501 e fecha, em vez de
               ignorar o corpo e dessincronizar o keep-alive. */
            long sent = send_error_page(&conn, 501, 0, head_only);
            log_request(client_ip, &request, 501, sent < 0 ? 0 : sent);
            close_gracefully = 1;
            break;
        }
        if (request.content_length > MAX_BODY_SIZE) {
            long sent = send_error_page(&conn, 413, 0, head_only);
            log_request(client_ip, &request, 413, sent < 0 ? 0 : sent);
            close_gracefully = 1;
            break;
        }

        if (request.expect_continue && request.content_length > 0) {
            static const char interim[] = "HTTP/1.1 100 Continue\r\n\r\n";
            if (send_all(&conn, interim, sizeof(interim) - 1) != 0) {
                break;
            }
        }

        /* Lê o corpo sempre que houver, para qualquer método, assim a
           conexão continua sincronizada para a próxima requisição. */
        char *body = NULL;
        size_t body_length = 0;
        if (request.content_length > 0) {
            body_length = (size_t)request.content_length;
            body = read_body(&conn, &buf, body_length);
            if (body == NULL) {
                break;
            }
        }

        int status;
        long bytes_sent = 0;

        if (handle_api(&conn, &request, body, body_length, head_only,
                       &status, &bytes_sent)) {
            /* resposta já enviada */
        } else if (strcmp(request.method, "GET") != 0 && !head_only) {
            status = 405;
            bytes_sent = send_error_page(&conn, status,
                                         request.keep_alive, 0);
        } else {
            char full_path[PATH_MAX];
            int resolved = resolve_path(root_dir, request.path, full_path,
                                        sizeof(full_path));
            if (resolved != 200) {
                status = resolved;
                bytes_sent = send_error_page(&conn, status,
                                             request.keep_alive, head_only);
            } else {
                bytes_sent = send_file(&conn, full_path,
                                       request.keep_alive, head_only,
                                       request.if_none_match,
                                       request.accept_encoding, &status);
            }
        }
        free(body);
        int connection_broken = bytes_sent < 0;
        log_request(client_ip, &request, status,
                    connection_broken ? 0 : bytes_sent);

        if (connection_broken || !request.keep_alive) {
            close_gracefully = !connection_broken;
            break;
        }
    }
    if (conn.ssl != NULL) {
        set_socket_timeouts(conn.fd, 1.0, 1.0);
        SSL_shutdown(conn.ssl);
    }
    if (close_gracefully) {
        graceful_close(&conn);
    }
    if (conn.ssl != NULL) {
        SSL_free(conn.ssl);
    }
}

/* Pool de threads: N trabalhadores fixos e uma fila limitada de
   conexões esperando. Se a fila encher, a conexão nova recebe 503
   na hora em vez de acumular sem limite. Os sockets em atendimento
   ficam registrados para o encerramento acordar quem estiver
   esperando (handshake, leitura ociosa) em vez de aguardar timeout. */
#define WORKER_COUNT 8
#define QUEUE_CAPACITY 64

struct job {
    int client_fd;
    char client_ip[INET6_ADDRSTRLEN];
};

struct thread_pool {
    pthread_t workers[WORKER_COUNT];
    struct job queue[QUEUE_CAPACITY];
    int head;
    int tail;
    int count;
    int shutting_down;
    int active_fds[WORKER_COUNT]; /* -1 = trabalhador livre */
    pthread_mutex_t mutex;
    pthread_cond_t has_job;
    const char *root_dir;
    SSL_CTX *ssl_ctx;
};

struct worker_arg {
    struct thread_pool *pool;
    int slot;
};

static void *worker_main(void *arg)
{
    struct worker_arg *worker = arg;
    struct thread_pool *pool = worker->pool;
    for (;;) {
        pthread_mutex_lock(&pool->mutex);
        while (pool->count == 0 && !pool->shutting_down) {
            pthread_cond_wait(&pool->has_job, &pool->mutex);
        }
        if (pool->count == 0 && pool->shutting_down) {
            pthread_mutex_unlock(&pool->mutex);
            return NULL;
        }
        struct job job = pool->queue[pool->head];
        pool->head = (pool->head + 1) % QUEUE_CAPACITY;
        pool->count--;
        /* Registra sob o mesmo lock da retirada: o encerramento
           sempre enxerga o socket de quem está atendendo. */
        pool->active_fds[worker->slot] = job.client_fd;
        pthread_mutex_unlock(&pool->mutex);

        handle_connection(job.client_fd, pool->root_dir, job.client_ip,
                          pool->ssl_ctx);

        pthread_mutex_lock(&pool->mutex);
        pool->active_fds[worker->slot] = -1;
        pthread_mutex_unlock(&pool->mutex);
        close(job.client_fd);
    }
}

static int pool_init(struct thread_pool *pool, struct worker_arg *args,
                     const char *root_dir, SSL_CTX *ssl_ctx)
{
    memset(pool, 0, sizeof(*pool));
    pool->root_dir = root_dir;
    pool->ssl_ctx = ssl_ctx;
    for (int i = 0; i < WORKER_COUNT; i++) {
        pool->active_fds[i] = -1;
    }
    pthread_mutex_init(&pool->mutex, NULL);
    pthread_cond_init(&pool->has_job, NULL);
    int created = 0;
    for (int i = 0; i < WORKER_COUNT; i++) {
        args[i].pool = pool;
        args[i].slot = i;
        if (pthread_create(&pool->workers[i], NULL, worker_main,
                           &args[i]) != 0) {
            pthread_mutex_lock(&pool->mutex);
            pool->shutting_down = 1;
            pthread_cond_broadcast(&pool->has_job);
            pthread_mutex_unlock(&pool->mutex);
            for (int j = 0; j < created; j++) {
                pthread_join(pool->workers[j], NULL);
            }
            pthread_mutex_destroy(&pool->mutex);
            pthread_cond_destroy(&pool->has_job);
            return -1;
        }
        created++;
    }
    return 0;
}

/* Retorna 0 se enfileirou, -1 se a fila estava cheia ou encerrando. */
static int pool_submit(struct thread_pool *pool, int client_fd,
                       const char *client_ip)
{
    pthread_mutex_lock(&pool->mutex);
    if (pool->shutting_down || pool->count >= QUEUE_CAPACITY) {
        pthread_mutex_unlock(&pool->mutex);
        return -1;
    }
    struct job *job = &pool->queue[pool->tail];
    job->client_fd = client_fd;
    snprintf(job->client_ip, sizeof(job->client_ip), "%s", client_ip);
    pool->tail = (pool->tail + 1) % QUEUE_CAPACITY;
    pool->count++;
    pthread_cond_signal(&pool->has_job);
    pthread_mutex_unlock(&pool->mutex);
    return 0;
}

static void pool_shutdown(struct thread_pool *pool)
{
    int queued[QUEUE_CAPACITY];
    int queued_count = 0;
    int active[WORKER_COUNT];
    pthread_mutex_lock(&pool->mutex);
    pool->shutting_down = 1;
    /* Conexões ainda na fila são recusadas; as em atendimento são
       acordadas com shutdown() para não esperar o timeout ocioso. */
    while (pool->count > 0) {
        queued[queued_count++] = pool->queue[pool->head].client_fd;
        pool->head = (pool->head + 1) % QUEUE_CAPACITY;
        pool->count--;
    }
    for (int i = 0; i < WORKER_COUNT; i++) {
        active[i] = pool->active_fds[i];
    }
    pthread_cond_broadcast(&pool->has_job);
    pthread_mutex_unlock(&pool->mutex);

    for (int i = 0; i < queued_count; i++) {
        close(queued[i]);
    }
    for (int i = 0; i < WORKER_COUNT; i++) {
        if (active[i] >= 0) {
            shutdown(active[i], SHUT_RDWR);
        }
    }
    for (int i = 0; i < WORKER_COUNT; i++) {
        pthread_join(pool->workers[i], NULL);
    }
    pthread_mutex_destroy(&pool->mutex);
    pthread_cond_destroy(&pool->has_job);
}

/* Cria um socket de escuta para um endereço literal (IPv4 ou IPv6).
   Retorna o fd ou -1. */
static int make_listener(const char *host, int port)
{
    struct sockaddr_storage address;
    memset(&address, 0, sizeof(address));
    int family;
    struct in_addr addr4;
    struct in6_addr addr6;
    if (inet_pton(AF_INET, host, &addr4) == 1) {
        family = AF_INET;
        struct sockaddr_in *in = (struct sockaddr_in *)&address;
        in->sin_family = AF_INET;
        in->sin_addr = addr4;
        in->sin_port = htons((unsigned short)port);
    } else if (inet_pton(AF_INET6, host, &addr6) == 1) {
        family = AF_INET6;
        struct sockaddr_in6 *in6 = (struct sockaddr_in6 *)&address;
        in6->sin6_family = AF_INET6;
        in6->sin6_addr = addr6;
        in6->sin6_port = htons((unsigned short)port);
    } else {
        return -2; /* endereço inválido */
    }

    int fd = socket(family, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    int reuse = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    if (family == AF_INET6) {
        /* "::" aceita IPv4 mapeado também; um endereço específico
           como "::1" fica só em IPv6 para conviver com o 127.0.0.1. */
        int v6only = IN6_IS_ADDR_UNSPECIFIED(&addr6) ? 0 : 1;
        setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &v6only, sizeof(v6only));
    }
    socklen_t length = family == AF_INET ? sizeof(struct sockaddr_in)
                                         : sizeof(struct sockaddr_in6);
    if (bind(fd, (struct sockaddr *)&address, length) != 0 ||
        listen(fd, BACKLOG) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* Fila cheia: recusa rápido com 503, inclusive em HTTPS (handshake
   com prazo curto para não travar o accept por muito tempo). */
static void reject_busy(int client_fd, SSL_CTX *ssl_ctx)
{
    set_socket_timeouts(client_fd, REJECT_TIMEOUT_SEC, REJECT_TIMEOUT_SEC);
    struct connection conn;
    conn.fd = client_fd;
    conn.ssl = NULL;
    if (ssl_ctx != NULL) {
        conn.ssl = SSL_new(ssl_ctx);
        if (conn.ssl == NULL) {
            close(client_fd);
            return;
        }
        if (SSL_set_fd(conn.ssl, client_fd) != 1 ||
            tls_accept(&conn, REJECT_TIMEOUT_SEC) != 0) {
            SSL_free(conn.ssl);
            close(client_fd);
            return;
        }
    }
    send_error_page(&conn, 503, 0, 0);
    if (conn.ssl != NULL) {
        SSL_shutdown(conn.ssl);
    }
    graceful_close(&conn);
    if (conn.ssl != NULL) {
        SSL_free(conn.ssl);
    }
    close(client_fd);
}

int server_run(const struct server_config *config)
{
    struct stat st;
    if (stat(config->root_dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
        fprintf(stderr,
                "Erro: pasta raiz '%s' não existe ou não é um diretório.\n",
                config->root_dir);
        return 1;
    }

    struct sigaction stop_action;
    memset(&stop_action, 0, sizeof(stop_action));
    stop_action.sa_handler = handle_stop_signal;
    sigemptyset(&stop_action.sa_mask);
    sigaction(SIGINT, &stop_action, NULL);
    sigaction(SIGTERM, &stop_action, NULL);

    signal(SIGPIPE, SIG_IGN);

    SSL_CTX *ssl_ctx = NULL;
    if (config->tls_cert != NULL) {
        ssl_ctx = SSL_CTX_new(TLS_server_method());
        /* use_certificate_chain_file carrega o certificado e a cadeia
           de intermediários do mesmo PEM; só o certificado folha
           fazia navegadores recusarem cadeias reais. */
        if (ssl_ctx == NULL ||
            SSL_CTX_use_certificate_chain_file(ssl_ctx,
                                               config->tls_cert) != 1 ||
            SSL_CTX_use_PrivateKey_file(ssl_ctx, config->tls_key,
                                        SSL_FILETYPE_PEM) != 1 ||
            SSL_CTX_check_private_key(ssl_ctx) != 1) {
            fprintf(stderr,
                    "Erro: não foi possível carregar certificado/chave TLS.\n");
            ERR_print_errors_fp(stderr);
            if (ssl_ctx != NULL) SSL_CTX_free(ssl_ctx);
            return 1;
        }
        SSL_CTX_set_min_proto_version(ssl_ctx, TLS1_2_VERSION);
        SSL_CTX_set_options(ssl_ctx, SSL_OP_NO_COMPRESSION |
                                         SSL_OP_CIPHER_SERVER_PREFERENCE);
    }

    /* Por padrão escuta só no loopback (IPv4 e IPv6): anunciar
       "localhost" escutando em todas as interfaces expunha a pasta
       para a rede inteira. Expor é decisão explícita via --host. */
    int listeners[2];
    int listener_count = 0;
    if (config->host != NULL) {
        int fd = make_listener(config->host, config->port);
        if (fd == -2) {
            fprintf(stderr,
                    "Erro: endereço '%s' inválido (use um IP literal, "
                    "como 127.0.0.1, ::1 ou 0.0.0.0).\n",
                    config->host);
            if (ssl_ctx != NULL) SSL_CTX_free(ssl_ctx);
            return 1;
        }
        if (fd < 0) {
            perror("bind/listen");
            if (ssl_ctx != NULL) SSL_CTX_free(ssl_ctx);
            return 1;
        }
        listeners[listener_count++] = fd;
    } else {
        int fd4 = make_listener("127.0.0.1", config->port);
        if (fd4 >= 0) listeners[listener_count++] = fd4;
        int fd6 = make_listener("::1", config->port);
        if (fd6 >= 0) listeners[listener_count++] = fd6;
        if (listener_count == 0) {
            perror("bind/listen");
            if (ssl_ctx != NULL) SSL_CTX_free(ssl_ctx);
            return 1;
        }
    }

    struct thread_pool pool;
    struct worker_arg worker_args[WORKER_COUNT];
    if (pool_init(&pool, worker_args, config->root_dir, ssl_ctx) != 0) {
        fprintf(stderr, "Erro: não foi possível criar as threads.\n");
        for (int i = 0; i < listener_count; i++) close(listeners[i]);
        if (ssl_ctx != NULL) SSL_CTX_free(ssl_ctx);
        return 1;
    }

    const char *scheme = ssl_ctx != NULL ? "https" : "http";
    if (config->host == NULL) {
        printf("Servidor %s ouvindo em %s://localhost:%d/ (raiz: %s, "
               "só loopback; use --host 0.0.0.0 para expor na rede)\n",
               ssl_ctx != NULL ? "HTTPS" : "HTTP", scheme, config->port,
               config->root_dir);
    } else if (strchr(config->host, ':') != NULL) {
        printf("Servidor %s ouvindo em %s://[%s]:%d/ (raiz: %s)\n",
               ssl_ctx != NULL ? "HTTPS" : "HTTP", scheme, config->host,
               config->port, config->root_dir);
    } else {
        printf("Servidor %s ouvindo em %s://%s:%d/ (raiz: %s)\n",
               ssl_ctx != NULL ? "HTTPS" : "HTTP", scheme, config->host,
               config->port, config->root_dir);
    }
    printf("Pressione Ctrl+C para encerrar.\n");
    fflush(stdout);

    while (!g_stop) {
        fd_set read_fds;
        FD_ZERO(&read_fds);
        int max_fd = -1;
        for (int i = 0; i < listener_count; i++) {
            FD_SET(listeners[i], &read_fds);
            if (listeners[i] > max_fd) max_fd = listeners[i];
        }
        struct timeval timeout;
        timeout.tv_sec = 1;
        timeout.tv_usec = 0;

        int ready = select(max_fd + 1, &read_fds, NULL, NULL, &timeout);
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

        for (int i = 0; i < listener_count && !g_stop; i++) {
            if (!FD_ISSET(listeners[i], &read_fds)) {
                continue;
            }
            struct sockaddr_storage client_address;
            socklen_t client_len = sizeof(client_address);
            int client_fd = accept(listeners[i],
                                   (struct sockaddr *)&client_address,
                                   &client_len);
            if (client_fd < 0) {
                if (errno != EINTR) {
                    perror("accept");
                }
                continue;
            }

            char client_ip[INET6_ADDRSTRLEN] = "desconhecido";
            if (client_address.ss_family == AF_INET) {
                inet_ntop(AF_INET,
                          &((struct sockaddr_in *)&client_address)->sin_addr,
                          client_ip, sizeof(client_ip));
            } else if (client_address.ss_family == AF_INET6) {
                inet_ntop(AF_INET6,
                          &((struct sockaddr_in6 *)&client_address)->sin6_addr,
                          client_ip, sizeof(client_ip));
            }

            if (pool_submit(&pool, client_fd, client_ip) != 0) {
                reject_busy(client_fd, ssl_ctx);
            }
        }
    }

    printf("\nEncerrando servidor...\n");
    fflush(stdout);
    for (int i = 0; i < listener_count; i++) {
        close(listeners[i]);
    }
    pool_shutdown(&pool);
    if (ssl_ctx != NULL) SSL_CTX_free(ssl_ctx);
    return 0;
}
