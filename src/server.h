#ifndef SERVER_H
#define SERVER_H

struct server_config {
    int port;
    const char *root_dir;
    const char *host;     /* NULL = só loopback (127.0.0.1 e ::1) */
    const char *tls_cert; /* NULL = HTTP puro */
    const char *tls_key;
};

/* Sobe o servidor e bloqueia até receber SIGINT ou SIGTERM.
   Retorna 0 em encerramento limpo e 1 em erro de inicialização. */
int server_run(const struct server_config *config);

#endif
