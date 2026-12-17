/*
 * http.h - HTTP/1.1 protocol handling for a single client connection.
 */
#ifndef LOCALFS_HTTP_H
#define LOCALFS_HTTP_H

/* Serve requests on `fd` (keep-alive aware) until the connection ends. */
void        http_handle_connection(int fd, int site, const char *client_ip);

const char *http_mime_type(const char *path);
const char *http_reason(int status);

/* Reserved URL namespace for built-in endpoints. */
#define LOCALFS_EVENTS_PATH "/__localfs/events"

#endif /* LOCALFS_HTTP_H */
