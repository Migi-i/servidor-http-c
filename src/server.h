#ifndef SERVER_H
#define SERVER_H

struct server_config {
    int port;
    const char *root_dir;
    const char *tls_cert; /* NULL = HTTP puro */
    const char *tls_key;
};

/* Sobe o servidor e bloqueia ate receber SIGINT ou SIGTERM.
   Retorna 0 em encerramento limpo e 1 em erro de inicializacao. */
int server_run(const struct server_config *config);

#endif
