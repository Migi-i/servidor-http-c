#ifndef MIME_H
#define MIME_H

/* Retorna o tipo MIME a partir da extensao do caminho.
   Nunca retorna NULL: extensoes desconhecidas viram octet-stream. */
const char *mime_type_for_path(const char *path);

#endif
