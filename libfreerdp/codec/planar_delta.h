/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * RDP6 Planar Codec Delta Encoding
 *
 * Copyright 2026 Caomengxuan Cao <114896873+caomengxuan666@users.noreply.github.com>
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef FREERDP_LIB_CODEC_PLANAR_DELTA_H
#define FREERDP_LIB_CODEC_PLANAR_DELTA_H

#include <limits.h>

#include <winpr/cast.h>
#include <winpr/crt.h>
#include <winpr/platform.h>
#include <winpr/wtypes.h>

static inline BYTE freerdp_bitmap_planar_delta_encode_value(BYTE current, BYTE previous)
{
	const int delta = (int)current - (int)previous;
	const int s2c1i = (delta >= 0) ? delta : (INT_MAX + delta) + 1;
	const int8_t s2c1 = WINPR_CXX_COMPAT_CAST(int8_t, s2c1i);
	const uint32_t s2c = (s2c1 >= 0) ? ((UINT32)s2c1 << 1) : (((UINT32)(~(s2c1) + 1) << 1) - 1);
	return (BYTE)s2c;
}

/* The lowest bit is the sign: 2 * n is n, 2 * n - 1 is -n */
static inline BYTE freerdp_bitmap_planar_delta_decode_value(BYTE delta, BYTE previous)
{
	return (BYTE)(previous + ((delta >> 1) ^ -(delta & 1)));
}

static inline void freerdp_bitmap_planar_delta_encode_scalar(const BYTE* WINPR_RESTRICT src,
                                                             const BYTE* WINPR_RESTRICT reference,
                                                             BYTE* WINPR_RESTRICT dst, size_t count)
{
	for (size_t x = 0; x < count; x++)
		dst[x] = freerdp_bitmap_planar_delta_encode_value(src[x], reference[x]);
}

#endif /* FREERDP_LIB_CODEC_PLANAR_DELTA_H */
