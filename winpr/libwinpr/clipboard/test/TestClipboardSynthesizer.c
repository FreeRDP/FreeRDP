#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <winpr/clipboard.h>
#include <winpr/user.h>

static const char original_text[] = "original";
static const char replacement_text[] = "replacement";
static const char override_text[] = "override";

WINPR_ATTR_MALLOC(free, 1)
static void* copy_result(const char* text, size_t size, UINT32* pSize)
{
	char* copy = malloc(size);
	if (!copy)
		return nullptr;

	memcpy(copy, text, size);
	*pSize = (UINT32)size;
	return copy;
}

WINPR_ATTR_MALLOC(free, 1)
static void* synthesize_original(wClipboard* clipboard, UINT32 formatId, const void* data,
                                 UINT32* pSize)
{
	WINPR_UNUSED(clipboard);
	WINPR_UNUSED(formatId);
	WINPR_UNUSED(data);
	return copy_result(original_text, sizeof(original_text), pSize);
}

WINPR_ATTR_MALLOC(free, 1)
static void* synthesize_replacement(wClipboard* clipboard, UINT32 formatId, const void* data,
                                    UINT32* pSize)
{
	WINPR_UNUSED(clipboard);
	WINPR_UNUSED(formatId);
	WINPR_UNUSED(data);
	return copy_result(replacement_text, sizeof(replacement_text), pSize);
}

WINPR_ATTR_MALLOC(free, 1)
static void* synthesize_override(wClipboard* clipboard, UINT32 formatId, const void* data,
                                 UINT32* pSize)
{
	WINPR_UNUSED(clipboard);
	WINPR_UNUSED(formatId);
	WINPR_UNUSED(data);
	return copy_result(override_text, sizeof(override_text), pSize);
}

WINPR_ATTR_NODISCARD
static BOOL expect_data(wClipboard* clipboard, UINT32 formatId, const char* expected,
                        size_t expectedSize)
{
	UINT32 size = 0;
	char* data = ClipboardGetData(clipboard, formatId, &size);
	if (!data)
	{
		(void)fprintf(stderr, "ClipboardGetData failed for format 0x%04x\n", formatId);
		return FALSE;
	}

	const BOOL match = (size == expectedSize) && (memcmp(data, expected, expectedSize) == 0);
	if (!match)
	{
		(void)fprintf(stderr, "unexpected synthesized data size %u, expected %u\n", size,
		              (unsigned)expectedSize);
	}

	free(data);
	return match;
}

WINPR_ATTR_NODISCARD
static BOOL test_reregister_custom_formats(void)
{
	BOOL rc = FALSE;
	wClipboard* clipboard = ClipboardCreate();
	if (!clipboard)
		return FALSE;

	const UINT32 sourceId = ClipboardRegisterFormat(clipboard, "test/x-source");
	const UINT32 syntheticId = ClipboardRegisterFormat(clipboard, "test/x-synthetic");
	if ((sourceId == 0) || (syntheticId == 0) || (sourceId == syntheticId))
		goto out;

	if (!ClipboardRegisterSynthesizer(clipboard, sourceId, syntheticId, synthesize_original))
		goto out;
	if (!ClipboardRegisterSynthesizer(clipboard, sourceId, syntheticId, synthesize_replacement))
		goto out;

	const char input[] = "input";
	if (!ClipboardSetData(clipboard, sourceId, input, sizeof(input)))
		goto out;

	const UINT32 count = ClipboardCountFormats(clipboard);
	if (count != 2)
	{
		(void)fprintf(stderr, "expected 2 formats after re-registration, got %u\n", count);
		goto out;
	}

	UINT32* formatIds = nullptr;
	const UINT32 idCount = ClipboardGetFormatIds(clipboard, &formatIds);
	UINT32 syntheticIdCount = 0;
	if (idCount == count)
	{
		for (UINT32 index = 0; index < idCount; index++)
		{
			if (formatIds[index] == syntheticId)
				syntheticIdCount++;
		}
	}
	free(formatIds);

	if ((idCount != count) || (syntheticIdCount != 1))
	{
		(void)fprintf(stderr, "expected exactly one synthetic format id, got %u in %u entries\n",
		              syntheticIdCount, idCount);
		goto out;
	}

	if (!expect_data(clipboard, syntheticId, replacement_text, sizeof(replacement_text)))
		goto out;

	rc = TRUE;
out:
	ClipboardDestroy(clipboard);
	return rc;
}

WINPR_ATTR_NODISCARD
static BOOL test_override_builtin_formats(void)
{
	BOOL rc = FALSE;
	wClipboard* clipboard = ClipboardCreate();
	if (!clipboard)
		return FALSE;

	if (!ClipboardRegisterSynthesizer(clipboard, CF_TEXT, CF_UNICODETEXT, synthesize_override))
		goto out;

	const char input[] = "input";
	if (!ClipboardSetData(clipboard, CF_TEXT, input, sizeof(input)))
		goto out;

	if (!expect_data(clipboard, CF_UNICODETEXT, override_text, sizeof(override_text)))
		goto out;

	rc = TRUE;
out:
	ClipboardDestroy(clipboard);
	return rc;
}

WINPR_ATTR_NODISCARD
static bool test_html(void)
{
	bool rc = true;
	wClipboard* c = ClipboardCreate();
	if (!c)
		return false;

	UINT32 html = ClipboardGetFormatId(c, "text/html");
	UINT32 ms = ClipboardRegisterFormat(c, "HTML Format");
	const char* in[] = {
		"<b>x</b>", "<html><body><b>MARK-HTML-7731</b> <i>italic</i></body></html>",
		"<html><body><b>0123456789012345678901234567890123456789</b></body></html>"
	};
	for (size_t i = 0; i < ARRAYSIZE(in); i++)
	{
		const char* cur = in[i];
		size_t n = strlen(cur) + 1;

		if (!ClipboardSetData(c, html, cur, n))
		{
			rc = false;
			break;
		}
		UINT32 sz = 0;
		void* d = ClipboardGetData(c, ms, &sz);
		printf("srcsize=%zu -> HTML Format %s size=%u\n", n, d ? "OK" : "NULL", d ? sz : 0);
		if (!d)
			rc = false;
		free(d);

		if (!rc)
			break;
	}
	ClipboardDestroy(c);
	return rc;
}

int TestClipboardSynthesizer(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	if (!test_reregister_custom_formats())
		return 1;
	if (!test_override_builtin_formats())
		return 1;
	if (!test_html())
		return -1;
	return 0;
}
