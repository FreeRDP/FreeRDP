/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * NSCodec Scalar Plane Decode
 *
 * Copyright 2011 Samsung, Author Jiten Pathy
 * Copyright 2012 Vic Lee
 * Copyright 2016 Armin Novak <armin.novak@thincast.com>
 * Copyright 2016 Thincast Technologies GmbH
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

#ifndef FREERDP_LIB_CODEC_NSC_DECODE_H
#define FREERDP_LIB_CODEC_NSC_DECODE_H

#include "nsc_types.h"

/* co and cg are raw plane samples, shift recovers their colorloss reduction */
static inline void nsc_decode_pixel(BYTE* WINPR_RESTRICT dst, BYTE y, BYTE co, BYTE cg, BYTE a,
                                    BYTE shift)
{
	const INT16 y_val = (INT16)y;
	const INT16 co_val = (INT16)(INT8)(((INT16)co) << shift);
	const INT16 cg_val = (INT16)(INT8)(((INT16)cg) << shift);
	const INT16 r_val = WINPR_ASSERTING_INT_CAST(int16_t, y_val + co_val - cg_val);
	const INT16 g_val = WINPR_ASSERTING_INT_CAST(int16_t, y_val + cg_val);
	const INT16 b_val = WINPR_ASSERTING_INT_CAST(int16_t, y_val - co_val - cg_val);

	dst[0] = MINMAX(b_val, 0, 0xFF);
	dst[1] = MINMAX(g_val, 0, 0xFF);
	dst[2] = MINMAX(r_val, 0, 0xFF);
	dst[3] = a;
}

static inline BOOL nsc_decode_scalar(NSC_CONTEXT* WINPR_RESTRICT context)
{
	size_t pos = 0;

	if (!context)
		return FALSE;

	const UINT16 rw = ROUND_UP_TO(context->width, 8);
	WINPR_ASSERT(context->ColorLossLevel >= 1);
	const BYTE shift = WINPR_ASSERTING_INT_CAST(BYTE, context->ColorLossLevel -
	                                                      1); /* colorloss recovery + YCoCg shift */
	BYTE* bmpdata = context->BitmapData;

	if (!bmpdata)
		return FALSE;

	for (size_t y = 0; y < context->height; y++)
	{
		const BYTE* yplane = nullptr;
		const BYTE* coplane = nullptr;
		const BYTE* cgplane = nullptr;
		const BYTE* aplane = context->priv->PlaneBuffers[3] + y * context->width; /* A */

		if (context->ChromaSubsamplingLevel)
		{
			yplane = context->priv->PlaneBuffers[0] + y * rw;                /* Y */
			coplane = context->priv->PlaneBuffers[1] + (y >> 1) * (rw >> 1); /* Co, supersampled */
			cgplane = context->priv->PlaneBuffers[2] + (y >> 1) * (rw >> 1); /* Cg, supersampled */
		}
		else
		{
			yplane = context->priv->PlaneBuffers[0] + y * context->width;  /* Y */
			coplane = context->priv->PlaneBuffers[1] + y * context->width; /* Co */
			cgplane = context->priv->PlaneBuffers[2] + y * context->width; /* Cg */
		}

		for (UINT32 x = 0; x < context->width; x++)
		{
			if (pos + 4 > context->BitmapDataLength)
				return FALSE;

			pos += 4;
			nsc_decode_pixel(bmpdata, *yplane, *coplane, *cgplane, *aplane, shift);
			bmpdata += 4;
			yplane++;
			coplane += (context->ChromaSubsamplingLevel ? x % 2 : 1);
			cgplane += (context->ChromaSubsamplingLevel ? x % 2 : 1);
			aplane++;
		}
	}

	return TRUE;
}

#endif /* FREERDP_LIB_CODEC_NSC_DECODE_H */
