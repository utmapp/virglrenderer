/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 */

#ifndef NPT_CAPS_H
#define NPT_CAPS_H

#include <stddef.h>
#include <stdint.h>

struct npt_d3d_library;

/* Reserve a fixed maximum because QEMU queries capset size before the server
 * starts. */
#define NPT_CAPS_D3D_MAX 3072u

/* Probe device features for guest adapter queries before the guest creates a
 * device. */
size_t
npt_caps_probe(const struct npt_d3d_library *lib, void *out, size_t max);

#endif /* NPT_CAPS_H */
