#include "mime.h"

#include <stddef.h>
#include <string.h>
#include <strings.h>

struct mime_entry {
    const char *extension;
    const char *type;
};

static const struct mime_entry MIME_TABLE[] = {
    {".html", "text/html; charset=utf-8"},
    {".htm", "text/html; charset=utf-8"},
    {".css", "text/css; charset=utf-8"},
    {".js", "text/javascript; charset=utf-8"},
    {".mjs", "text/javascript; charset=utf-8"},
    {".json", "application/json; charset=utf-8"},
    {".txt", "text/plain; charset=utf-8"},
    {".md", "text/markdown; charset=utf-8"},
    {".xml", "application/xml; charset=utf-8"},
    {".svg", "image/svg+xml"},
    {".png", "image/png"},
    {".jpg", "image/jpeg"},
    {".jpeg", "image/jpeg"},
    {".gif", "image/gif"},
    {".webp", "image/webp"},
    {".ico", "image/x-icon"},
    {".pdf", "application/pdf"},
    {".woff", "font/woff"},
    {".woff2", "font/woff2"},
    {".ttf", "font/ttf"},
    {".mp3", "audio/mpeg"},
    {".mp4", "video/mp4"},
    {NULL, NULL},
};

const char *mime_type_for_path(const char *path)
{
    if (path == NULL) {
        return "application/octet-stream";
    }

    const char *dot = strrchr(path, '.');
    const char *slash = strrchr(path, '/');
    if (dot == NULL || (slash != NULL && dot < slash)) {
        return "application/octet-stream";
    }

    for (size_t i = 0; MIME_TABLE[i].extension != NULL; i++) {
        if (strcasecmp(dot, MIME_TABLE[i].extension) == 0) {
            return MIME_TABLE[i].type;
        }
    }
    return "application/octet-stream";
}
