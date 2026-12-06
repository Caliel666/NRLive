// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// ffx_blob_decompress.h inflates blobs that start with its compression magic. The Optical Flow SPIR-V in
// third_party/fidelityfx/gen is never compressed, so miniz itself is left out (as in our OptiScaler fork).
typedef unsigned char mz_uint8;
typedef unsigned long mz_ulong;
#define MZ_OK 0
inline int mz_uncompress(unsigned char*, mz_ulong*, const unsigned char*, mz_ulong) { return -3; }
