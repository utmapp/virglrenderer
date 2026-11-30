/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 */

#ifndef NPT_CAPS_H
#define NPT_CAPS_H

#include <stddef.h>
#include <stdint.h>

struct npt_d3d_library;

/* The most a list of D3D capabilities takes in the capset: the capset's
 * size is asked for before any back end can be, so the room is fixed.
 * Three quarters of a page: the list crosses the render server's sockets
 * in one message. */
#define NPT_CAPS_D3D_MAX 3072u

/* Ask the loaded back end what a guest driver asks a device before it has
 * one, and write the answers as a list of npt_capset_d3d_entry
 * (neptune-protocol/npt_protocol_transport.h).  Creates a D3D11 and a D3D12
 * device for the purpose and releases them.  Returns the bytes written, 0
 * when no device could be made. */
size_t
npt_caps_probe(const struct npt_d3d_library *lib, void *out, size_t max);

#endif /* NPT_CAPS_H */
