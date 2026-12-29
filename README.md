<a id="readme-top"></a>

<h1 align="center">Servidor HTTP em C</h1>

<p align="center">
  Servidor HTTP/1.1 escrito do zero em C11, só com sockets POSIX: sem biblioteca HTTP e sem framework.
  <br />
  <a href="https://github.com/Migi-i/servidor-http-c/issues">Reportar problema</a>
  ·
  <a href="https://github.com/Migi-i/servidor-http-c/issues">Sugerir melhoria</a>
</p>

<p align="center">
  <img alt="Testes" src="https://img.shields.io/badge/testes-43%20unit%C3%A1rios%20%2B%2030%20integra%C3%A7%C3%A3o-brightgreen.svg" />
  <a href="LICENSE"><img src="https://img.shields.io/badge/licen%C3%A7a-MIT-blue.svg" alt="Licença MIT" /></a>
</p>

## Sumário

- [Sobre o projeto](#sobre-o-projeto)
- [Feito com](#feito-com)
- [Recursos](#recursos)
- [Como rodar](#como-rodar)
- [Uso](#uso)
- [Arquitetura](#arquitetura)
- [Testes](#testes)
- [Segurança](#segurança)
- [Roteiro](#roteiro)
- [Contribuindo](#contribuindo)
- [Licença](#licença)
- [Autor](#autor)
- [Agradecimentos](#agradecimentos)

## Sobre o projeto

Todo site precisa de um programa que entrega as páginas para quem acessa. Normalmente esse programa é o Apache ou o Nginx. Este projeto é esse programa, escrito do zero em C: ele recebe o pedido do navegador, entende o que foi pedido, encontra o arquivo e devolve a resposta, tudo feito à mão para entender como a web funciona por baixo dos panos.

O parse das requisições, a resolução de caminhos, o cache, a compressão e as respostas de erro são código próprio. As únicas bibliotecas externas são a zlib, para o gzip, e o OpenSSL, para o HTTPS opcional.

<p align="right">(<a href="#readme-top">voltar ao topo</a>)</p>

### Feito com

![C](https://img.shields.io/badge/C11-00599C?style=for-the-badge&logo=c&logoColor=white)
![POSIX](https://img.shields.io/badge/sockets%20POSIX-333333?style=for-the-badge)
![Make](https://img.shields.io/badge/Make-427819?style=for-the-badge&logo=gnu&logoColor=white)

C11 com sockets POSIX e threads, compilado com `-Wall -Wextra -Wpedantic` sem warnings.

<p align="right">(<a href="#readme-top">voltar ao topo</a>)</p>

## Recursos

- Arquivos estáticos de uma pasta (`www/` por padrão), com `index.html` automático na raiz e nas pastas
- Tipos MIME corretos para HTML, CSS, JavaScript, JSON, imagens e fontes
- Métodos GET, HEAD e POST, com rota de API simples: `GET /api/status` e `POST /api/echo` (corpo até 64 KiB, acima disso responde 413)
- Keep-alive do HTTP/1.1, com timeout de conexão ociosa
- Cache com `ETag` e `If-None-Match`: se o arquivo não mudou, responde 304 sem corpo
- Compressão gzip para arquivos de texto quando o cliente aceita, com `Vary: Accept-Encoding`
- Pool de 8 threads com fila limitada de 64 conexões: cliente lento não trava os outros e, se a fila encher, a conexão nova recebe 503
- HTTPS opcional com OpenSSL (TLS 1.2 ou mais novo), com `--tls-cert` e `--tls-key`
- Respostas 400, 403, 404, 405, 413, 414 e 500 com página de erro própria
- Log de requisições com data, IP, método, caminho, status e bytes
- Encerramento limpo com Ctrl+C (SIGINT) ou SIGTERM

<p align="right">(<a href="#readme-top">voltar ao topo</a>)</p>

## Como rodar

Requisitos: Linux ou macOS, `gcc` (ou `clang`), `make`, zlib e OpenSSL (`zlib1g-dev` e `libssl-dev` no Debian/Ubuntu) e `curl` para os testes.

```bash
git clone https://github.com/Migi-i/servidor-http-c.git
cd servidor-http-c
make run
```

Depois abra [http://localhost:8080/](http://localhost:8080/) no navegador. A página que aparece foi entregue por este servidor. Para encerrar, pressione Ctrl+C no terminal.

<p align="right">(<a href="#readme-top">voltar ao topo</a>)</p>

## Uso

```bash
make build        # compila sem warnings
make run          # sobe em http://localhost:8080/
make test         # testes unitários e de integração
make clean        # remove a pasta build/
```

Porta e pasta diferentes:

```bash
./build/servidor --port 3000 --root www
./build/servidor --help
```

Testando a API:

```bash
curl http://localhost:8080/api/status
curl -X POST --data 'oi, servidor' http://localhost:8080/api/echo
```

HTTPS com certificado autoassinado de teste:

```bash
openssl req -x509 -newkey rsa:2048 -nodes -days 365 \
  -keyout chave.pem -out cert.pem -subj "/CN=localhost"
./build/servidor --port 8443 --root www --tls-cert cert.pem --tls-key chave.pem
# abra https://localhost:8443/ (o navegador avisa do certificado caseiro)
```

<p align="right">(<a href="#readme-top">voltar ao topo</a>)</p>

## Arquitetura

O código é dividido em módulos pequenos, cada um com uma responsabilidade:

| Arquivo | Responsabilidade |
| --- | --- |
| `src/main.c` | Lê os argumentos de linha de comando e inicia o servidor |
| `src/server.c` | Sockets, accept, pool de threads, sinais, log e envio de arquivos |
| `src/http.c` | Parse da requisição, decodificação de URL e checagem de traversal |
| `src/mime.c` | Tabela de extensões para tipos MIME |
| `www/` | Arquivos estáticos servidos, com página de exemplo |
| `tests/test.sh` | Testes de integração usando curl |
| `tests/unit.c` | Testes unitários do parser, caminhos e MIME |

Fluxo de uma requisição:

1. O processo principal escuta na porta e aceita a conexão.
2. A conexão entra na fila da pool e uma thread livre atende.
3. A thread lê os cabeçalhos, faz o parse e valida o caminho.
4. O caminho é resolvido dentro da raiz com `realpath`, o que bloqueia `..` e links simbólicos para fora da pasta servida.
5. O arquivo é enviado com cabeçalhos HTTP/1.1 completos, incluindo `Content-Length`, `Content-Type`, `ETag`, `Date` e `Connection`.
6. Se o cliente pediu keep-alive, a thread espera a próxima requisição na mesma conexão, com timeout de 5 segundos.

<p align="right">(<a href="#readme-top">voltar ao topo</a>)</p>

## Testes

```bash
make test
```

São dois conjuntos:

- **Unitários** (`tests/unit.c`, ou `make test-unit`): 43 verificações do parser HTTP, decodificação de caminhos, checagem de traversal, textos de status e tabela MIME, chamando as funções direto, sem rede.
- **Integração** (`tests/test.sh`): 30 verificações que sobem o servidor numa porta de teste e validam com curl a página inicial, tipos MIME, HEAD, 404, path traversal simples e codificado, método não suportado, keep-alive, query string, a API, ETag/304, gzip, 20 requisições em paralelo e HTTPS com certificado autoassinado gerado na hora.

<p align="right">(<a href="#readme-top">voltar ao topo</a>)</p>

## Segurança

- Proteção contra path traversal, inclusive com caminho codificado (`%2e%2e`) e links simbólicos que apontam para fora da raiz, resolvendo o caminho final com `realpath` antes de servir.
- Corpo de POST limitado a 64 KiB, com resposta 413 acima disso.
- Fila de conexões limitada: sob carga excessiva, conexões novas recebem 503 em vez de derrubar o servidor.
- SIGPIPE ignorado, para um cliente que desconecta no meio não derrubar o processo.

<p align="right">(<a href="#readme-top">voltar ao topo</a>)</p>

## Roteiro

- [x] Arquivos estáticos com tipos MIME e página de erro própria
- [x] Proteção contra path traversal e keep-alive
- [x] POST com corpo e rota de API simples
- [x] Cache com ETag e resposta 304
- [x] Compressão gzip para arquivos de texto
- [x] Pool de threads no lugar de um processo por conexão
- [x] HTTPS com OpenSSL
- [x] Testes unitários e de integração
- [ ] HTTP/2
- [ ] Range requests, para baixar arquivo em partes
- [ ] Log em arquivo com rotação

Veja as [issues abertas](https://github.com/Migi-i/servidor-http-c/issues) para ideias e problemas conhecidos.

<p align="right">(<a href="#readme-top">voltar ao topo</a>)</p>

## Contribuindo

Contribuições são bem-vindas. Se você tem uma sugestão que deixaria o projeto melhor, abra uma issue ou faça um fork e um pull request:

1. Faça um fork do projeto
2. Crie sua branch (`git checkout -b feature/minha-ideia`)
3. Commit suas mudanças (`git commit -m 'feat: minha ideia'`)
4. Push para a branch (`git push origin feature/minha-ideia`)
5. Abra um Pull Request

Se o projeto te ajudou a entender como um servidor funciona, uma estrela no repositório também conta. ⭐

<p align="right">(<a href="#readme-top">voltar ao topo</a>)</p>

## Licença

Distribuído sob a licença MIT. Veja [LICENSE](LICENSE) para mais informações.

<p align="right">(<a href="#readme-top">voltar ao topo</a>)</p>

## Autor

Pedro Henrique Gonçalves, estudante de ADS na FAETERJ, desenvolvedor web e UX/UI designer.

- GitHub: [@Migi-i](https://github.com/Migi-i)
- Projeto: [github.com/Migi-i/servidor-http-c](https://github.com/Migi-i/servidor-http-c)

<p align="right">(<a href="#readme-top">voltar ao topo</a>)</p>

## Agradecimentos

- [Best-README-Template](https://github.com/othneildrew/Best-README-Template): inspiração para a estrutura deste README
- [zlib](https://zlib.net/): compressão gzip
- [OpenSSL](https://www.openssl.org/): suporte a HTTPS

<p align="right">(<a href="#readme-top">voltar ao topo</a>)</p>
