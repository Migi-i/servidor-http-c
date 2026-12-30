#include "server.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void print_usage(const char *program)
{
    printf("Uso: %s [--port PORTA] [--host ENDEREÇO] [--root PASTA] "
           "[--tls-cert CERT --tls-key CHAVE]\n",
           program);
    printf("  --port PORTA    Porta TCP (padrão: 8080)\n");
    printf("  --host ENDEREÇO IP literal para escutar (padrão: só loopback, "
           "127.0.0.1 e ::1;\n");
    printf("                  use 0.0.0.0 ou :: para expor na rede)\n");
    printf("  --root PASTA    Pasta com os arquivos estáticos (padrão: www)\n");
    printf("  --tls-cert ARQ  Certificado PEM para HTTPS, com a cadeia se "
           "houver (exige --tls-key)\n");
    printf("  --tls-key ARQ   Chave privada PEM para HTTPS\n");
    printf("  --help          Mostra esta ajuda\n");
}

int main(int argc, char *argv[])
{
    struct server_config config;
    config.port = 8080;
    config.root_dir = "www";
    config.host = NULL;
    config.tls_cert = NULL;
    config.tls_key = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage(argv[0]);
            return 0;
        }
        if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            char *endptr = NULL;
            long port = strtol(argv[++i], &endptr, 10);
            if (endptr == argv[i] || *endptr != '\0' || port < 1 ||
                port > 65535) {
                fprintf(stderr, "Erro: porta inválida.\n");
                return 1;
            }
            config.port = (int)port;
        } else if (strcmp(argv[i], "--host") == 0 && i + 1 < argc) {
            config.host = argv[++i];
        } else if (strcmp(argv[i], "--root") == 0 && i + 1 < argc) {
            config.root_dir = argv[++i];
        } else if (strcmp(argv[i], "--tls-cert") == 0 && i + 1 < argc) {
            config.tls_cert = argv[++i];
        } else if (strcmp(argv[i], "--tls-key") == 0 && i + 1 < argc) {
            config.tls_key = argv[++i];
        } else {
            fprintf(stderr, "Erro: argumento desconhecido '%s'.\n", argv[i]);
            print_usage(argv[0]);
            return 1;
        }
    }

    if ((config.tls_cert == NULL) != (config.tls_key == NULL)) {
        fprintf(stderr, "Erro: --tls-cert e --tls-key andam juntos.\n");
        return 1;
    }
    return server_run(&config);
}
