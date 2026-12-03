// ATRAC3plus decoder used by cellAdec (see atrac3p.cpp).
#pragma once
#include "core/common.h"

struct Atrac3pDecoder;
Atrac3pDecoder* atrac3p_open(int channels);  // nullptr: not a channel count ATRAC3plus has
void atrac3p_close(Atrac3pDecoder* d);
// One frame without its 8-byte header, into 2048 samples per channel. False: damaged, out is not written.
bool atrac3p_decode(Atrac3pDecoder* d, const u8* data, int size, float (*out)[2048]);
