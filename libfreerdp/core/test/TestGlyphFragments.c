/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Glyph fragment cache unit test
 *
 * Copyright 2026 Cong Zhang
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

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../cache/glyph.c" // NOLINT(bugprone-suspicious-include)
#include "../../cache/cache.h"

typedef struct
{
	rdpContext context;
	rdpGraphics graphics;
	rdpCache cache;
	rdpGlyph prototype;
	UINT32 drawCount;
} glyph_test_fixture;

WINPR_ATTR_NODISCARD
static BOOL test_begin_draw(rdpContext* context, INT32 x, INT32 y, INT32 width, INT32 height,
                            UINT32 bgcolor, UINT32 fgcolor, BOOL fOpRedundant)
{
	WINPR_UNUSED(context);
	WINPR_UNUSED(x);
	WINPR_UNUSED(y);
	WINPR_UNUSED(width);
	WINPR_UNUSED(height);
	WINPR_UNUSED(bgcolor);
	WINPR_UNUSED(fgcolor);
	WINPR_UNUSED(fOpRedundant);
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL test_end_draw(rdpContext* context, INT32 x, INT32 y, INT32 width, INT32 height,
                          UINT32 bgcolor, UINT32 fgcolor)
{
	WINPR_UNUSED(context);
	WINPR_UNUSED(x);
	WINPR_UNUSED(y);
	WINPR_UNUSED(width);
	WINPR_UNUSED(height);
	WINPR_UNUSED(bgcolor);
	WINPR_UNUSED(fgcolor);
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL test_draw(rdpContext* context, const rdpGlyph* glyph, INT32 x, INT32 y, INT32 w,
                      INT32 h, INT32 sx, INT32 sy, BOOL fOpRedundant)
{
	WINPR_UNUSED(glyph);
	WINPR_UNUSED(x);
	WINPR_UNUSED(y);
	WINPR_UNUSED(w);
	WINPR_UNUSED(h);
	WINPR_UNUSED(sx);
	WINPR_UNUSED(sy);
	WINPR_UNUSED(fOpRedundant);

	glyph_test_fixture* fixture = (glyph_test_fixture*)context;
	fixture->drawCount++;
	return TRUE;
}

static void test_glyph_free(rdpContext* context, rdpGlyph* glyph)
{
	WINPR_UNUSED(context);
	free(glyph);
}

WINPR_ATTR_MALLOC(test_glyph_free, 2)
static rdpGlyph* test_glyph_new(void)
{
	rdpGlyph* glyph = calloc(1, sizeof(*glyph));
	if (!glyph)
		return nullptr;

	glyph->Free = test_glyph_free;
	glyph->Draw = test_draw;
	glyph->cx = 1;
	glyph->cy = 1;
	return glyph;
}

static void glyph_test_teardown(glyph_test_fixture* fixture);

WINPR_ATTR_NODISCARD
static BOOL glyph_test_setup(glyph_test_fixture* fixture)
{
	memset(fixture, 0, sizeof(*fixture));

	fixture->context.settings = freerdp_settings_new(0);
	if (!fixture->context.settings)
		return FALSE;

	if (!freerdp_settings_set_uint32(fixture->context.settings, FreeRDP_DesktopWidth, 1920))
		goto fail;

	fixture->context.graphics = &fixture->graphics;
	fixture->context.cache = &fixture->cache;
	fixture->graphics.context = &fixture->context;
	fixture->graphics.Glyph_Prototype = &fixture->prototype;
	fixture->prototype.BeginDraw = test_begin_draw;
	fixture->prototype.EndDraw = test_end_draw;
	fixture->prototype.Draw = test_draw;

	fixture->cache.glyph = glyph_cache_new(&fixture->context);
	if (!fixture->cache.glyph)
		goto fail;

	for (UINT32 x = 0; x < 3; x++)
	{
		rdpGlyph* glyph = test_glyph_new();
		if (!glyph)
			goto fail;

		if (!glyph_cache_put(fixture->cache.glyph, 0, x, glyph))
		{
			test_glyph_free(&fixture->context, glyph);
			goto fail;
		}
	}

	return TRUE;

fail:
	glyph_test_teardown(fixture);
	return FALSE;
}

static void glyph_test_teardown(glyph_test_fixture* fixture)
{
	glyph_cache_free(fixture->cache.glyph);
	freerdp_settings_free(fixture->context.settings);
}

WINPR_ATTR_NODISCARD
static BOOL run_glyph_fragment_order(glyph_test_fixture* fixture, const BYTE* data, UINT32 length,
                                     UINT32 ulCharInc)
{
	return update_process_glyph_fragments(&fixture->context, data, length, 0, ulCharInc,
	                                      SO_HORIZONTAL, 0, 0, 10, 10, 0, 0, 100, 100, 0, 0, 100,
	                                      100, FALSE);
}

int TestGlyphFragments(WINPR_ATTR_UNUSED int argc, WINPR_ATTR_UNUSED char* argv[])
{
	int rc = -1;
	glyph_test_fixture fixture;

	if (!glyph_test_setup(&fixture))
		return -1;

	/* A proportional-font USE operation is followed by its positioning delta.
	 * If the delta is not consumed it is misinterpreted as glyph index 5. */
	const BYTE cachedFragment[] = { 0, 1 };
	if (!glyph_cache_fragment_put(fixture.cache.glyph, 0, sizeof(cachedFragment), cachedFragment))
		goto fail;

	const BYTE useWithDelta[] = { GLYPH_FRAGMENT_USE, 0, 5 };
	if (!run_glyph_fragment_order(&fixture, useWithDelta, sizeof(useWithDelta), 0))
	{
		(void)fprintf(stderr, "valid USE fragment delta sequence rejected\n");
		goto fail;
	}

	if (fixture.drawCount != 1)
	{
		(void)fprintf(stderr, "USE fragment draw count %" PRIu32 ", expected 1\n",
		              fixture.drawCount);
		goto fail;
	}

	/* ADD stores the size bytes immediately preceding the operation. There is
	 * no inline fragment payload after the ADD size byte. */
	const BYTE addFragments[] = { 1, GLYPH_FRAGMENT_ADD, 3, 1, 2, GLYPH_FRAGMENT_ADD, 4, 1 };
	if (!run_glyph_fragment_order(&fixture, addFragments, sizeof(addFragments), 1))
	{
		(void)fprintf(stderr, "valid ADD fragment sequence rejected\n");
		goto fail;
	}

	for (UINT32 x = 0; x < 2; x++)
	{
		UINT32 size = 0;
		const BYTE slot = (BYTE)(x + 3);
		const BYTE expected = (BYTE)(x + 1);
		const BYTE* fragment = glyph_cache_fragment_get(fixture.cache.glyph, slot, &size);
		if (!fragment || (size != 1) || (fragment[0] != expected))
		{
			(void)fprintf(stderr, "fragment slot %u mismatch\n", (unsigned)slot);
			goto fail;
		}
	}

	rc = 0;
fail:
	glyph_test_teardown(&fixture);
	return rc;
}
