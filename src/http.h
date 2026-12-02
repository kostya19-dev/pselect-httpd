#ifndef HTTP_H
#define HTTP_H

#include <stddef.h>

#include "conn.h"

void http_handle_request(struct conn *c, size_t hdr_end);

void http_error(struct conn *c, int status);

#endif
