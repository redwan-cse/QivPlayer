// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdio>

#ifndef GFXSTREAM_ERROR
#define GFXSTREAM_ERROR(...) ((void)std::fprintf(stderr, "[qiv_gfx error] " __VA_ARGS__))
#endif
#ifndef GFXSTREAM_WARNING
#define GFXSTREAM_WARNING(...) ((void)std::fprintf(stderr, "[qiv_gfx warn] " __VA_ARGS__))
#endif
#ifndef GFXSTREAM_FATAL
#define GFXSTREAM_FATAL(...) ((void)std::fprintf(stderr, "[qiv_gfx fatal] " __VA_ARGS__))
#endif
#ifndef DECODER_DEBUG_LOG
#define DECODER_DEBUG_LOG(...) ((void)0)
#endif
