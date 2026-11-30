/*
 * Copyright 2021 Google LLC
 * SPDX-License-Identifier: MIT
 */

#ifndef PROXY_CLIENT_H
#define PROXY_CLIENT_H

#include "proxy_common.h"

struct proxy_client {
   struct proxy_socket socket;
};

struct proxy_client *
proxy_client_create(struct proxy_server *srv, uint32_t flags);

void
proxy_client_destroy(struct proxy_client *client);

bool
proxy_client_reset(struct proxy_client *client);

bool
proxy_client_create_context(struct proxy_client *client,
                            uint32_t ctx_id,
                            uint32_t capset_id,
                            size_t ctx_name_len,
                            const char *ctx_name,
                            int *out_ctx_fd);

bool
proxy_client_destroy_context(struct proxy_client *client, uint32_t ctx_id);

/* Have the server make the worker which answers proxy_client_neptune_caps
 * now, without waiting for it. */
bool
proxy_client_neptune_caps_start(struct proxy_client *client);

/* The Neptune back end's D3D capabilities, asked of a worker made for it;
 * the bytes written to out, 0 for none.  Takes as long as the rest of
 * loading the back end and making its devices does, within the server's
 * deadline. */
size_t
proxy_client_neptune_caps(struct proxy_client *client, void *out, size_t max);

#endif /* PROXY_CLIENT_H */
