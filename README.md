# Servidor HTTP/1.1 em C

Um servidor HTTP/1.1 escrito do zero em C11, usando apenas sockets POSIX.
Sem bibliotecas HTTP, sem frameworks (so a zlib, para o gzip): o parse das requisicoes, a resolucao
de caminhos e as respostas sao feitos a mao, para entender como a web
funciona por baixo dos panos.

## O que ele faz

- Serve arquivos estaticos de uma pasta (`www/` por padrao)
- Tipos MIME corretos para HTML, CSS, JavaScript, JSON, imagens e fontes
- Pagina inicial automatica: `/` serve `index.html`, e pastas servem o
  `index.html` de dentro delas
- Respostas 400, 403, 404, 405, 414 e 500 com pagina de erro propria
- Protecao contra path traversal, inclusive com caminho codificado
  (`%2e%2e`) e links simbolicos que apontam para fora da raiz
- Keep-alive do HTTP/1.1, com timeout de conexao ociosa
- Compressao gzip para arquivos de texto quando o cliente manda
  `Accept-Encoding: gzip`, com `Vary: Accept-Encoding`
- Cache com `ETag` (inode, tamanho e mtime) e `If-None-Match`: se o
  arquivo nao mudou, responde 304 sem corpo
- Pool de 8 threads com fila limitada de 64 conexoes: clientes lentos
  nao travam os outros e, se a fila encher, a conexao nova recebe 503
- Log de requisicoes com data, IP, metodo, caminho, status e bytes
- Encerramento limpo com Ctrl+C (SIGINT) ou SIGTERM
- HTTPS opcional com OpenSSL (TLS 1.2 ou mais novo): basta passar
  `--tls-cert` e `--tls-key` com arquivos PEM
- Metodos GET, HEAD e POST
- Rota de API simples: `GET /api/status` e `POST /api/echo`, que le o
  corpo da requisicao (ate 64 KiB, acima disso responde 413) e devolve
  o conteudo em JSON

## Como rodar

Requisitos: Linux ou macOS, `gcc` (ou `clang`), `make`, zlib e OpenSSL (`zlib1g-dev` e `libssl-dev`
no Debian/Ubuntu) e `curl` para os testes.

```bash
make build        # compila com -Wall -Wextra -Wpedantic, sem warnings
make run          # sobe em http://localhost:8080/
make test         # roda os testes de integracao com curl
make clean        # remove a pasta build/
```

Porta e pasta diferentes:

```bash
./build/servidor --port 3000 --root www
./build/servidor --help
```

Depois abra `http://localhost:8080/` no navegador. Para encerrar,
pressione Ctrl+C no terminal.

HTTPS com certificado autoassinado de teste:

```bash
openssl req -x509 -newkey rsa:2048 -nodes -days 365 \
  -keyout chave.pem -out cert.pem -subj "/CN=localhost"
./build/servidor --port 8443 --root www --tls-cert cert.pem --tls-key chave.pem
# abra https://localhost:8443/ (o navegador avisa do certificado caseiro)
```

## Arquitetura

O codigo e dividido em modulos pequenos, cada um com uma responsabilidade:

| Arquivo | Responsabilidade |
| --- | --- |
| `src/main.c` | Le os argumentos de linha de comando e inicia o servidor |
| `src/server.c` | Sockets, accept, pool de threads, sinais, log e envio de arquivos |
| `src/http.c` | Parse da requisicao, decodificacao de URL e checagem de traversal |
| `src/mime.c` | Tabela de extensoes para tipos MIME |
| `www/` | Arquivos estaticos servidos, com pagina de exemplo |
| `tests/test.sh` | Testes de integracao usando curl |
| `tests/unit.c` | Testes unitarios do parser, caminhos e MIME |

Fluxo de uma requisicao:

1. O processo principal escuta na porta e aceita a conexao.
2. A conexao entra na fila da pool e uma thread livre a atende.
3. O filho le os cabecalhos, faz o parse e valida o caminho.
4. O caminho e resolvido dentro da raiz com `realpath`, o que bloqueia
   `..` e links simbolicos para fora da pasta servida.
5. O arquivo e enviado com cabecalhos HTTP/1.1 completos, incluindo
   `Content-Length`, `Content-Type`, `Date` e `Connection`.
6. Se o cliente pediu keep-alive, a thread espera a proxima requisicao
   na mesma conexao, com timeout de 5 segundos.

## Testes

`make test` roda os dois conjuntos:

- Unitarios (`tests/unit.c`, ou `make test-unit`): parser HTTP,
  decodificacao de caminhos, checagem de traversal, textos de status
  e tabela MIME, chamando as funcoes direto, sem rede.
- Integracao (`tests/test.sh`): sobe o servidor numa porta de teste e
  valida com curl pagina inicial, tipos MIME, HEAD, 404, path traversal
  simples e codificado, metodo nao suportado, keep-alive, query string,
  a API (`/api/status`, `/api/echo` com corpo, escape JSON e 413),
  ETag/304, gzip, 20 requisicoes em paralelo e HTTPS com certificado
  autoassinado gerado na hora.

## O que eu aprendi

- Como funciona o ciclo de vida de um socket TCP: `socket`, `bind`,
  `listen`, `accept` e o cuidado com escritas parciais no `send`.
- Por que tratar sinais importa: encerrar limpo com SIGINT e ignorar
  SIGPIPE para um cliente que desconecta nao derrubar o servidor.
- Que seguranca de caminho nao e so bloquear a string `..`: a URL precisa
  ser decodificada antes da checagem, e o caminho final precisa ser
  comparado com a raiz usando `realpath`.
- Como o keep-alive muda o desenho do servidor: a conexao vira um loop
  de requisicoes, e qualquer dessincronia no parse quebra as seguintes.
- A importancia de compilar com `-Wall -Wextra` desde o comeco e de ter
  testes automatizados que sobem o servidor de verdade.

## Proximos passos

A lista original foi concluida: POST com API, ETag/304, gzip, pool de
threads, HTTPS e testes unitarios. Ideias futuras: HTTP/2, range
requests e log em arquivo com rotacao.

