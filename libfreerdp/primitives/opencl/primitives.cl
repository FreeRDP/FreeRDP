/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Optimized operations using openCL
 * vi:ts=4 sw=4
 *
 * Copyright 2019 David Fort <contact@hardening-consulting.com>
 * Copyright 2019 Rangee Gmbh
 *
 * Licensed under the Apache License, Version 2.0 (the "License"); you may
 * not use this file except in compliance with the License. You may obtain
 * a copy of the License at http://www.apache.org/licenses/LICENSE-2.0.
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express
 * or implied. See the License for the specific language governing
 * permissions and limitations under the License.
 */

uchar clamp_uc(int v, short l, short h)
{
	if (v > h)
		v = h;
	if (v < l)
		v = l;
	return (uchar)v;
}

/* CONDITIONAL_CLIP of prim_internal.h: the filtered value only where it is 30 or more away */
short conditional_clip(int v, short original)
{
	const short out = clamp_uc(v, 0, 255);
	if (abs(out - original) < 30)
		return original;
	return out;
}

/* A 4:4:4 chroma sample as the CPU primitives take it (general_YUV444ToRGB_DOUBLE_ROW): at the
 * top left of each whole 2x2 block (a column beside it and a row below it), four times the
 * sample minus its three neighbours, where that differs enough from the sample. */
short chroma444(__global const uchar* buf, unsigned stride, unsigned x, unsigned y)
{
	const short c = buf[y * stride + x];
	if ((x % 2 != 0) || (y % 2 != 0) || (x + 1 >= get_global_size(0)) ||
	    (y + 1 >= get_global_size(1)))
		return c;
	const int sub =
	    buf[y * stride + x + 1] + buf[(y + 1) * stride + x] + buf[(y + 1) * stride + x + 1];
	return conditional_clip(4 * c - sub, c);
}

/* One pixel of a 32 bit format: R, G and B at the byte offsets r, g and b. The fourth byte is
 * left alone, as the CPU primitives leave it.
 *
 * | R |   ( | 256     0    403 | |    Y    | )
 * | G | = ( | 256   -48   -120 | | U - 128 | ) >> 8
 * | B |   ( | 256   475      0 | | V - 128 | )
 */
void write_pixel(__global uchar* dest, short Y, short U, short V, int r, int g, int b)
{
	const int y256 = 256 * Y;
	const short D = U - 128;
	const short E = V - 128;
	dest[r] = clamp_uc((y256 + (403 * E)) >> 8, 0, 255);
	dest[g] = clamp_uc((y256 - (48 * D) - (120 * E)) >> 8, 0, 255);
	dest[b] = clamp_uc((y256 + (475 * D)) >> 8, 0, 255);
}

/* yuv420_to_<format>_1b: chroma planes of half the width and height */
#define YUV420_KERNEL(format, r, g, b)                                                          \
	__kernel void yuv420_to_##format##_1b(__global const uchar* bufY, unsigned strideY,         \
	                                      __global const uchar* bufU, unsigned strideU,         \
	                                      __global const uchar* bufV, unsigned strideV,         \
	                                      __global uchar* dest, unsigned strideDest)            \
	{                                                                                           \
		const unsigned x = get_global_id(0);                                                    \
		const unsigned y = get_global_id(1);                                                    \
		write_pixel(dest + strideDest * y + x * 4, bufY[y * strideY + x],                       \
		            bufU[(y / 2) * strideU + x / 2], bufV[(y / 2) * strideV + x / 2], r, g, b); \
	}

/* yuv444_to_<format>_1b: chroma planes of the full size, filtered as the CPU does */
#define YUV444_KERNEL(format, r, g, b)                                                        \
	__kernel void yuv444_to_##format##_1b(__global const uchar* bufY, unsigned strideY,       \
	                                      __global const uchar* bufU, unsigned strideU,       \
	                                      __global const uchar* bufV, unsigned strideV,       \
	                                      __global uchar* dest, unsigned strideDest)          \
	{                                                                                         \
		const unsigned x = get_global_id(0);                                                  \
		const unsigned y = get_global_id(1);                                                  \
		write_pixel(dest + strideDest * y + x * 4, bufY[y * strideY + x],                     \
		            chroma444(bufU, strideU, x, y), chroma444(bufV, strideV, x, y), r, g, b); \
	}

/* nv12_to_<format>_1b: one plane of interleaved U/V pairs (U first) of half the height */
#define NV12_KERNEL(format, r, g, b)                                                              \
	__kernel void nv12_to_##format##_1b(__global const uchar* bufY, unsigned strideY,             \
	                                    __global const uchar* bufUV, unsigned strideUV,           \
	                                    __global uchar* dest, unsigned strideDest)                \
	{                                                                                             \
		const unsigned x = get_global_id(0);                                                      \
		const unsigned y = get_global_id(1);                                                      \
		__global const uchar* uv = bufUV + (y / 2) * strideUV + (x / 2) * 2;                      \
		write_pixel(dest + strideDest * y + x * 4, bufY[y * strideY + x], uv[0], uv[1], r, g, b); \
	}

/* the byte offsets of R, G and B per byte order; an X format takes the kernel of its A twin,
 * as no kernel writes the fourth byte */
#define ALL_FORMATS(KERNEL) \
	KERNEL(rgba, 0, 1, 2)   \
	KERNEL(bgra, 2, 1, 0)   \
	KERNEL(argb, 1, 2, 3)   \
	KERNEL(abgr, 3, 2, 1)

ALL_FORMATS(YUV420_KERNEL)
ALL_FORMATS(YUV444_KERNEL)
ALL_FORMATS(NV12_KERNEL)
