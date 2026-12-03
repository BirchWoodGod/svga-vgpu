/*
 * The UMD is built as one translation unit: in C, d3d10.h defines its
 * D3D10_* constants as external const objects, which would collide at link
 * time if more than one file included it. SPDX-License-Identifier: MIT
 */
#include "umd.c"
#include "funcs.c"
#include "dx.c"
#include "d3d10.c"
#include "crt.c"
