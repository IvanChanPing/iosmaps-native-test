# EDTAA3

Purpose: generic antialiased Euclidean distance transform for platform-rendered glyph masks.
Invocation: glyph_sdf.hpp on the native raster worker; Actions compiles the same source for glyph_check.
Contract: unmodified freetype-gl files at commit ecf48bc72b9ef7d493a2491b9adcaa1504d01252.
Android owns shaping and glyph drawing; VectorKit evidence owns buckets, lifetime, scale, padding and RG8 mapping.
This library supplies no font, map artwork, label policy or iOS behavior.
Verification: Actions sign/clamp/stride fixture and actual Android glyph/tour checks.

- Source: https://github.com/rougier/freetype-gl/tree/ecf48bc72b9ef7d493a2491b9adcaa1504d01252
- edtaa3func.c SHA256: 87f74493298541c97bca3209e2606c91a8407af32b76b90d9434883b8e430488
- edtaa3func.h SHA256: 9d14b4367276f25a200f8ae932791030c5b3e00bb9b3cde61cdcfca7c035a469
- The C implementation carries MIT terms; the header carries BSD two-clause terms. Both original notices
  are preserved in source and distributed in the APK at assets/licenses/edtaa3.txt.
