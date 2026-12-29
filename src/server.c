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

#define BACKLOG 128
#define REQUEST_BUFFER_SIZE 16384
#define FILE_BUFFER_SIZE 16384
#define KEEP_ALIVE_TIMEOUT_SEC 5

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
    const char *extra = (status == 405) ? "Allow: GET, HEAD\r\n" : NULL;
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

static long send_file(int fd, const char *file_path, int keep_alive,
                      int head_only, int *status_out)
{
    FILE *file = fopen(file_path, "rb");
    if (file == NULL) {
        *status_out = 404;
        return send_error_page(fd, 404, keep_alive, head_only);
    }

    struct stat st;
    if (stat(file_path, &st) != 0 || !S_ISREG(st.st_mode)) {
        fclose(file);
        *status_out = 404;
        return send_error_page(fd, 404, keep_alive, head_only);
    }

    *status_out = 200;
    if (send_headers(fd, 200, mime_type_for_path(file_path),
                     (long)st.st_size, keep_alive, NULL) != 0) {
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

/* Le ate o fim dos cabecalhos (\r\n\r\n ou \n\n). Retorna o total lido,
   0 se o cliente fechou e -1 em erro ou requisicao grande demais. */
static ssize_t read_request(int fd, char *buffer, size_t buffer_size)
{
    size_t total = 0;
    while (total + 1 < buffer_size) {
        ssize_t received = recv(fd, buffer + total, buffer_size - total - 1, 0);
        if (received < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (received == 0) {
            break;
        }
        total += (size_t)received;
        buffer[total] = '\0';
        if (strstr(buffer, "\r\n\r\n") != NULL ||
            strstr(buffer, "\n\n") != NULL) {
            return (ssize_t)total;
        }
    }
    buffer[total] = '\0';
    if (total == 0) {
        return 0;
    }
    if (total + 1 >= buffer_size) {
        return -1;
    }
    return (ssize_t)total;
}

static void handle_connection(int client_fd, const char *root_dir,
                              const char *client_ip)
{
    struct timeval timeout;
    timeout.tv_sec = KEEP_ALIVE_TIMEOUT_SEC;
    timeout.tv_usec = 0;
    setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

    char *buffer = malloc(REQUEST_BUFFER_SIZE);
    if (buffer == NULL) {
        return;
    }

    for (;;) {
        ssize_t received = read_request(client_fd, buffer, REQUEST_BUFFER_SIZE);
        if (received <= 0) {
            break;
        }

        struct http_request request;
        if (http_parse_request(buffer, &request) != 0) {
            struct http_request fallback;
            memset(&fallback, 0, sizeof(fallback));
            strcpy(fallback.method, "-");
            strcpy(fallback.raw_target, "-");
            strcpy(fallback.version, "-");
            long sent = send_error_page(client_fd, 400, 0, 0);
            log_request(client_ip, &fallback, 400, sent);
            break;
        }

        int head_only = (strcmp(request.method, "HEAD") == 0);
        int status;
        long bytes_sent = 0;

        if (strcmp(request.method, "GET") != 0 && !head_only) {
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
                                       request.keep_alive, head_only, &status);
            }
        }
        log_request(client_ip, &request, status, bytes_sent);

        if (!request.keep_alive) {
            break;
        }
        /* Requisicoes GET e HEAD nao tem corpo esperado aqui. Se vier
           Content-Length, fechamos para nao dessincronizar o proximo
           parse na mesma conexao. */
        if (request.content_length > 0) {
            break;
        }
    }
    free(buffer);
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
