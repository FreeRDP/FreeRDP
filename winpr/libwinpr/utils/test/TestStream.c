#include <winpr/crt.h>
#include <winpr/print.h>
#include <winpr/crypto.h>
#include <winpr/stream.h>

WINPR_ATTR_NODISCARD
static BOOL TestStream_Verify(wStream* s, size_t mincap, size_t len, size_t pos)
{
	if (Stream_Buffer(s) == nullptr)
	{
		printf("stream buffer is null\n");
		return FALSE;
	}

	if (Stream_ConstPointer(s) == nullptr)
	{
		printf("stream pointer is null\n");
		return FALSE;
	}

	if (Stream_PointerAs(s, BYTE) < Stream_Buffer(s))
	{
		printf("stream pointer (%p) or buffer (%p) is invalid\n", Stream_ConstPointer(s),
		       (void*)Stream_Buffer(s));
		return FALSE;
	}

	if (Stream_Capacity(s) < mincap)
	{
		printf("stream capacity is %" PRIuz " but minimum expected value is %" PRIuz "\n",
		       Stream_Capacity(s), mincap);
		return FALSE;
	}

	if (Stream_Length(s) != len)
	{
		printf("stream has unexpected length (%" PRIuz " instead of %" PRIuz ")\n",
		       Stream_Length(s), len);
		return FALSE;
	}

	if (Stream_GetPosition(s) != pos)
	{
		printf("stream has unexpected position (%" PRIuz " instead of %" PRIuz ")\n",
		       Stream_GetPosition(s), pos);
		return FALSE;
	}

	if (Stream_GetPosition(s) > Stream_Length(s))
	{
		printf("stream position (%" PRIuz ") exceeds length (%" PRIuz ")\n", Stream_GetPosition(s),
		       Stream_Length(s));
		return FALSE;
	}

	if (Stream_GetPosition(s) > Stream_Capacity(s))
	{
		printf("stream position (%" PRIuz ") exceeds capacity (%" PRIuz ")\n",
		       Stream_GetPosition(s), Stream_Capacity(s));
		return FALSE;
	}

	if (Stream_Length(s) > Stream_Capacity(s))
	{
		printf("stream length (%" PRIuz ") exceeds capacity (%" PRIuz ")\n", Stream_Length(s),
		       Stream_Capacity(s));
		return FALSE;
	}

	if (Stream_GetRemainingLength(s) != len - pos)
	{
		printf("stream remaining length (%" PRIuz " instead of %" PRIuz ")\n",
		       Stream_GetRemainingLength(s), len - pos);
		return FALSE;
	}

	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL TestStream_New(void)
{
	/* Test creation of a 0-size stream with no buffer */
	wStream* s = Stream_New(nullptr, 0);

	if (s)
		return FALSE;
	Stream_Free(s, TRUE);

	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL TestStream_Static(void)
{
	BYTE buffer[20] = WINPR_C_ARRAY_INIT;
	wStream staticStream = WINPR_C_ARRAY_INIT;
	wStream* s = &staticStream;
	UINT16 v = 0;
	/* Test creation of a static stream */
	Stream_StaticInit(s, buffer, sizeof(buffer));
	Stream_Write_UINT16(s, 0xcab1);
	Stream_ResetPosition(s);
	Stream_Read_UINT16(s, v);

	if (v != 0xcab1)
		return FALSE;

	Stream_ResetPosition(s);
	Stream_Write_UINT16(s, 1);

	if (!Stream_EnsureRemainingCapacity(s, 10)) /* we can ask for 10 bytes */
		return FALSE;

	/* 30 is bigger than the buffer, it will be reallocated on the heap */
	if (!Stream_EnsureRemainingCapacity(s, 30) || !s->isOwner)
		return FALSE;

	Stream_Write_UINT16(s, 2);
	Stream_ResetPosition(s);
	Stream_Read_UINT16(s, v);

	if (v != 1)
		return FALSE;

	Stream_Read_UINT16(s, v);

	if (v != 2)
		return FALSE;

	// Intentional warning as the stream is not allocated.
	// Still, Stream_Free should not release such memory, therefore this statement
	// is required to test that.
	WINPR_PRAGMA_DIAG_PUSH
	WINPR_PRAGMA_DIAG_IGNORED_MISMATCHED_DEALLOC
	Stream_Free(s, TRUE);
	WINPR_PRAGMA_DIAG_POP
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL TestStream_Create(size_t count, BOOL selfAlloc)
{
	size_t len = 0;
	size_t cap = 0;
	wStream* s = nullptr;
	void* buffer = nullptr;

	for (size_t i = 0; i < count; i++)
	{
		len = cap = i + 1;

		if (selfAlloc)
		{
			if (!(buffer = malloc(cap)))
			{
				printf("%s: failed to allocate buffer of size %" PRIuz "\n", __func__, cap);
				goto fail;
			}
		}

		if (!(s = Stream_New(selfAlloc ? buffer : nullptr, len)))
		{
			printf("%s: Stream_New failed for stream #%" PRIuz "\n", __func__, i);
			goto fail;
		}

		if (!TestStream_Verify(s, cap, len, 0))
		{
			goto fail;
		}

		for (size_t pos = 0; pos < len; pos++)
		{
			if (!Stream_SetPosition(s, pos))
				goto fail;
			Stream_SealLength(s);

			if (!TestStream_Verify(s, cap, pos, pos))
			{
				goto fail;
			}
		}

		if (selfAlloc)
		{
			memset(buffer, (BYTE)(i % 256), cap);

			if (memcmp(buffer, Stream_Buffer(s), cap) != 0)
			{
				printf("%s: buffer memory corruption\n", __func__);
				goto fail;
			}
		}

		Stream_Free(s, buffer == nullptr);
		free(buffer);
	}

	return TRUE;
fail:
	free(buffer);

	if (s)
	{
		Stream_Free(s, buffer == nullptr);
	}

	return FALSE;
}

WINPR_ATTR_NODISCARD
static BOOL TestStream_Extent(UINT32 maxSize)
{
	wStream* s = nullptr;
	BOOL result = FALSE;

	if (!(s = Stream_New(nullptr, 1)))
	{
		printf("%s: Stream_New failed\n", __func__);
		return FALSE;
	}

	for (UINT32 i = 1; i < maxSize; i++)
	{
		if (i % 2)
		{
			if (!Stream_EnsureRemainingCapacity(s, i))
				goto fail;
		}
		else
		{
			if (!Stream_EnsureCapacity(s, i))
				goto fail;
		}

		if (!Stream_SetPosition(s, i))
			goto fail;
		Stream_SealLength(s);

		if (!TestStream_Verify(s, i, i, i))
		{
			printf("%s: failed to verify stream in iteration %" PRIu32 "\n", __func__, i);
			goto fail;
		}
	}

	result = TRUE;
fail:

	if (s)
	{
		Stream_Free(s, TRUE);
	}

	return result;
}

WINPR_ATTR_NODISCARD
static BOOL TestStream_ExtentOverflow(void)
{
	const size_t capacity = 256;
	const size_t position = 20;
	/* position + size or capacity + size exceed SIZE_MAX */
	const size_t sizes[] = { SIZE_MAX - capacity + 1, SIZE_MAX - position, SIZE_MAX };
	BOOL result = FALSE;

	wStream* s = Stream_New(nullptr, capacity);
	if (!s)
	{
		printf("%s: Stream_New failed\n", __func__);
		return FALSE;
	}

	if (!Stream_SetPosition(s, position))
		goto fail;

	for (size_t i = 0; i < ARRAYSIZE(sizes); i++)
	{
		if (Stream_EnsureRemainingCapacity(s, sizes[i]))
		{
			printf("%s: size %" PRIuz " must be rejected\n", __func__, sizes[i]);
			goto fail;
		}

		if ((Stream_Capacity(s) != capacity) || (Stream_GetPosition(s) != position))
			goto fail;
	}

	result = TRUE;
fail:
	Stream_Free(s, TRUE);
	return result;
}

#define Stream_Peek_UINT8_BE Stream_Peek_UINT8
#define Stream_Read_UINT8_BE Stream_Read_UINT8
#define Stream_Peek_Get_UINT8_BE Stream_Peek_Get_UINT8
#define Stream_Get_UINT8_BE Stream_Get_UINT8
#define Stream_Peek_INT8_BE Stream_Peek_INT8
#define Stream_Peek_Get_INT8_BE Stream_Peek_Get_INT8
#define Stream_Read_INT8_BE Stream_Read_INT8
#define Stream_Get_INT8_BE Stream_Get_INT8

#define TestStream_PeekAndRead(_s, _r, _t)                            \
	do                                                                \
	{                                                                 \
		_t _a = 0;                                                    \
		_t _b = 0;                                                    \
		BYTE* _p = Stream_Buffer(_s);                                 \
		Stream_ResetPosition(_s);                                     \
		Stream_Peek_##_t(_s, _a);                                     \
		Stream_Read_##_t(_s, _b);                                     \
		if (_a != _b)                                                 \
		{                                                             \
			printf("%s: test1 " #_t "_LE failed\n", __func__);        \
			(_r) = FALSE;                                             \
		}                                                             \
		Stream_Rewind(_s, sizeof(_t));                                \
		const _t _d = Stream_Peek_Get_##_t(_s);                       \
		const _t _c = Stream_Get_##_t(_s);                            \
		if (_c != _d)                                                 \
		{                                                             \
			printf("%s: test1 " #_t "_LE failed\n", __func__);        \
			(_r) = FALSE;                                             \
		}                                                             \
		for (size_t _i = 0; _i < sizeof(_t); _i++)                    \
		{                                                             \
			if (((_a >> (_i * 8)) & 0xFF) != _p[_i])                  \
			{                                                         \
				printf("%s: test2 " #_t "_LE failed\n", __func__);    \
				(_r) = FALSE;                                         \
				break;                                                \
			}                                                         \
		}                                                             \
		/* printf("a: 0x%016llX\n", a); */                            \
		Stream_ResetPosition(_s);                                     \
		Stream_Peek_##_t##_BE(_s, _a);                                \
		Stream_Read_##_t##_BE(_s, _b);                                \
		if (_a != _b)                                                 \
		{                                                             \
			printf("%s: test1 " #_t "_BE failed\n", __func__);        \
			(_r) = FALSE;                                             \
		}                                                             \
		Stream_Rewind(_s, sizeof(_t));                                \
		const _t _e = Stream_Peek_Get_##_t##_BE(_s);                  \
		const _t _f = Stream_Get_##_t##_BE(_s);                       \
		if (_e != _f)                                                 \
		{                                                             \
			printf("%s: test1 " #_t "_BE failed\n", __func__);        \
			(_r) = FALSE;                                             \
		}                                                             \
		for (size_t _i = 0; _i < sizeof(_t); _i++)                    \
		{                                                             \
			if (((_a >> (_i * 8)) & 0xFF) != _p[sizeof(_t) - _i - 1]) \
			{                                                         \
				printf("%s: test2 " #_t "_BE failed\n", __func__);    \
				(_r) = FALSE;                                         \
				break;                                                \
			}                                                         \
		}                                                             \
		/* printf("a: 0x%016llX\n", a); */                            \
	} while (0)

WINPR_ATTR_NODISCARD
static BOOL TestStream_WriteAndRead(UINT64 value)
{
	union
	{
		UINT8 u8;
		UINT16 u16;
		UINT32 u32;
		UINT64 u64;
		INT8 i8;
		INT16 i16;
		INT32 i32;
		INT64 i64;
	} val;
	val.u64 = value;

	wStream* s = Stream_New(nullptr, 1024);
	if (!s)
		return FALSE;
	BOOL rc = FALSE;

	{
		Stream_Write_UINT8(s, val.u8);
		Stream_Rewind_UINT8(s);
		const UINT8 ru8 = Stream_Get_UINT8(s);
		Stream_Rewind_UINT8(s);
		if (val.u8 != ru8)
			goto fail;
	}
	{
		Stream_Write_UINT16(s, val.u16);
		Stream_Rewind_UINT16(s);
		const UINT16 ru = Stream_Get_UINT16(s);
		Stream_Rewind_UINT16(s);
		if (val.u16 != ru)
			goto fail;
	}
	{
		Stream_Write_UINT16_BE(s, val.u16);
		Stream_Rewind_UINT16(s);
		const UINT16 ru = Stream_Get_UINT16_BE(s);
		Stream_Rewind_UINT16(s);
		if (val.u16 != ru)
			goto fail;
	}
	{
		Stream_Write_UINT32(s, val.u32);
		Stream_Rewind_UINT32(s);
		const UINT32 ru = Stream_Get_UINT32(s);
		Stream_Rewind_UINT32(s);
		if (val.u32 != ru)
			goto fail;
	}
	{
		Stream_Write_UINT32_BE(s, val.u32);
		Stream_Rewind_UINT32(s);
		const UINT32 ru = Stream_Get_UINT32_BE(s);
		Stream_Rewind_UINT32(s);
		if (val.u32 != ru)
			goto fail;
	}
	{
		Stream_Write_UINT64(s, val.u64);
		Stream_Rewind_UINT64(s);
		const UINT64 ru = Stream_Get_UINT64(s);
		Stream_Rewind_UINT64(s);
		if (val.u64 != ru)
			goto fail;
	}
	{
		Stream_Write_UINT64_BE(s, val.u64);
		Stream_Rewind_UINT64(s);
		const UINT64 ru = Stream_Get_UINT64_BE(s);
		Stream_Rewind_UINT64(s);
		if (val.u64 != ru)
			goto fail;
	}
	{
		Stream_Write_INT8(s, val.i8);
		Stream_Rewind(s, 1);
		const INT8 ru8 = Stream_Get_INT8(s);
		Stream_Rewind(s, 1);
		if (val.i8 != ru8)
			goto fail;
	}
	{
		Stream_Write_INT16(s, val.i16);
		Stream_Rewind(s, 2);
		const INT16 ru = Stream_Get_INT16(s);
		Stream_Rewind(s, 2);
		if (val.i16 != ru)
			goto fail;
	}
	{
		Stream_Write_INT16_BE(s, val.i16);
		Stream_Rewind(s, 2);
		const INT16 ru = Stream_Get_INT16_BE(s);
		Stream_Rewind(s, 2);
		if (val.i16 != ru)
			goto fail;
	}
	{
		Stream_Write_INT32(s, val.i32);
		Stream_Rewind(s, 4);
		const INT32 ru = Stream_Get_INT32(s);
		Stream_Rewind(s, 4);
		if (val.i32 != ru)
			goto fail;
	}
	{
		Stream_Write_INT32_BE(s, val.i32);
		Stream_Rewind(s, 4);
		const INT32 ru = Stream_Get_INT32_BE(s);
		Stream_Rewind(s, 4);
		if (val.i32 != ru)
			goto fail;
	}
	{
		Stream_Write_INT64(s, val.i64);
		Stream_Rewind(s, 8);
		const INT64 ru = Stream_Get_INT64(s);
		Stream_Rewind(s, 8);
		if (val.i64 != ru)
			goto fail;
	}
	{
		Stream_Write_INT64_BE(s, val.i64);
		Stream_Rewind(s, 8);
		const INT64 ru = Stream_Get_INT64_BE(s);
		Stream_Rewind(s, 8);
		if (val.i64 != ru)
			goto fail;
	}

	rc = TRUE;
fail:
	Stream_Free(s, TRUE);
	return rc;
}

WINPR_ATTR_NODISCARD
static BOOL TestStream_Reading(void)
{
	BYTE src[] = { 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08 };
	wStream* s = nullptr;
	BOOL result = TRUE;

	if (!(s = Stream_New(src, sizeof(src))))
	{
		printf("%s: Stream_New failed\n", __func__);
		return FALSE;
	}

	TestStream_PeekAndRead(s, result, UINT8);
	TestStream_PeekAndRead(s, result, INT8);
	TestStream_PeekAndRead(s, result, UINT16);
	TestStream_PeekAndRead(s, result, INT16);
	TestStream_PeekAndRead(s, result, UINT32);
	TestStream_PeekAndRead(s, result, INT32);
	TestStream_PeekAndRead(s, result, UINT64);
	TestStream_PeekAndRead(s, result, INT64);
	Stream_Free(s, FALSE);
	return result;
}

WINPR_ATTR_NODISCARD
static BOOL TestStream_Write(void)
{
	BOOL rc = FALSE;
	UINT8 u8 = 0;
	UINT16 u16 = 0;
	UINT32 u32 = 0;
	UINT64 u64 = 0;
	const BYTE data[] = "someteststreamdata";
	wStream* s = Stream_New(nullptr, 100);

	if (!s)
		goto out;

	if (s->pointer != s->buffer)
		goto out;

	Stream_Write(s, data, sizeof(data));

	if (memcmp(Stream_Buffer(s), data, sizeof(data)) == 0)
		rc = TRUE;

	if (s->pointer != s->buffer + sizeof(data))
		goto out;

	Stream_ResetPosition(s);

	if (s->pointer != s->buffer)
		goto out;

	Stream_Write_UINT8(s, 42);

	if (s->pointer != s->buffer + 1)
		goto out;

	Stream_ResetPosition(s);

	if (s->pointer != s->buffer)
		goto out;

	Stream_Peek_UINT8(s, u8);

	if (u8 != 42)
		goto out;

	Stream_Write_UINT16(s, 0x1234);

	if (s->pointer != s->buffer + 2)
		goto out;

	Stream_ResetPosition(s);

	if (s->pointer != s->buffer)
		goto out;

	Stream_Peek_UINT16(s, u16);

	if (u16 != 0x1234)
		goto out;

	Stream_Write_UINT32(s, 0x12345678UL);

	if (s->pointer != s->buffer + 4)
		goto out;

	Stream_ResetPosition(s);

	if (s->pointer != s->buffer)
		goto out;

	Stream_Peek_UINT32(s, u32);

	if (u32 != 0x12345678UL)
		goto out;

	Stream_Write_UINT64(s, 0x1234567890ABCDEFULL);

	if (s->pointer != s->buffer + 8)
		goto out;

	Stream_ResetPosition(s);

	if (s->pointer != s->buffer)
		goto out;

	Stream_Peek_UINT64(s, u64);

	if (u64 != 0x1234567890ABCDEFULL)
		goto out;

out:
	Stream_Free(s, TRUE);
	return rc;
}

WINPR_ATTR_NODISCARD
static BOOL TestStream_Seek(void)
{
	BOOL rc = FALSE;
	wStream* s = Stream_New(nullptr, 100);

	if (!s)
		goto out;

	if (s->pointer != s->buffer)
		goto out;

	Stream_Seek(s, 5);

	if (s->pointer != s->buffer + 5)
		goto out;

	Stream_Seek_UINT8(s);

	if (s->pointer != s->buffer + 6)
		goto out;

	Stream_Seek_UINT16(s);

	if (s->pointer != s->buffer + 8)
		goto out;

	Stream_Seek_UINT32(s);

	if (s->pointer != s->buffer + 12)
		goto out;

	Stream_Seek_UINT64(s);

	if (s->pointer != s->buffer + 20)
		goto out;

	rc = TRUE;
out:
	Stream_Free(s, TRUE);
	return rc;
}

WINPR_ATTR_NODISCARD
static BOOL TestStream_Rewind(void)
{
	BOOL rc = FALSE;
	wStream* s = Stream_New(nullptr, 100);

	if (!s)
		goto out;

	if (s->pointer != s->buffer)
		goto out;

	Stream_Seek(s, 100);

	if (s->pointer != s->buffer + 100)
		goto out;

	Stream_Rewind(s, 10);

	if (s->pointer != s->buffer + 90)
		goto out;

	Stream_Rewind_UINT8(s);

	if (s->pointer != s->buffer + 89)
		goto out;

	Stream_Rewind_UINT16(s);

	if (s->pointer != s->buffer + 87)
		goto out;

	Stream_Rewind_UINT32(s);

	if (s->pointer != s->buffer + 83)
		goto out;

	Stream_Rewind_UINT64(s);

	if (s->pointer != s->buffer + 75)
		goto out;

	rc = TRUE;
out:
	Stream_Free(s, TRUE);
	return rc;
}

WINPR_ATTR_NODISCARD
static BOOL TestStream_Zero(void)
{
	BOOL rc = FALSE;
	const BYTE data[] = "someteststreamdata";
	wStream* s = Stream_New(nullptr, sizeof(data));

	if (!s)
		goto out;

	Stream_Write(s, data, sizeof(data));

	if (memcmp(Stream_Buffer(s), data, sizeof(data)) != 0)
		goto out;

	Stream_ResetPosition(s);

	if (s->pointer != s->buffer)
		goto out;

	Stream_Zero(s, 5);

	if (s->pointer != s->buffer + 5)
		goto out;

	if (memcmp(Stream_ConstPointer(s), data + 5, sizeof(data) - 5) != 0)
		goto out;

	Stream_ResetPosition(s);

	if (s->pointer != s->buffer)
		goto out;

	for (UINT32 x = 0; x < 5; x++)
	{
		UINT8 val = 0;
		Stream_Read_UINT8(s, val);

		if (val != 0)
			goto out;
	}

	rc = TRUE;
out:
	Stream_Free(s, TRUE);
	return rc;
}

WINPR_ATTR_NODISCARD
static BOOL TestStream_Fill(void)
{
	BOOL rc = FALSE;
	const BYTE fill[7] = "XXXXXXX";
	const BYTE data[] = "someteststreamdata";
	wStream* s = Stream_New(nullptr, sizeof(data));

	if (!s)
		goto out;

	Stream_Write(s, data, sizeof(data));

	if (memcmp(Stream_Buffer(s), data, sizeof(data)) != 0)
		goto out;

	Stream_ResetPosition(s);

	if (s->pointer != s->buffer)
		goto out;

	Stream_Fill(s, fill[0], sizeof(fill));

	if (s->pointer != s->buffer + sizeof(fill))
		goto out;

	if (memcmp(Stream_ConstPointer(s), data + sizeof(fill), sizeof(data) - sizeof(fill)) != 0)
		goto out;

	Stream_ResetPosition(s);

	if (s->pointer != s->buffer)
		goto out;

	if (memcmp(Stream_ConstPointer(s), fill, sizeof(fill)) != 0)
		goto out;

	rc = TRUE;
out:
	Stream_Free(s, TRUE);
	return rc;
}

WINPR_ATTR_NODISCARD
static BOOL TestStream_Copy(void)
{
	BOOL rc = FALSE;
	const BYTE data[] = "someteststreamdata";
	wStream* s = Stream_New(nullptr, sizeof(data));
	wStream* d = Stream_New(nullptr, sizeof(data));

	if (!s || !d)
		goto out;

	if (s->pointer != s->buffer)
		goto out;

	Stream_Write(s, data, sizeof(data));

	if (memcmp(Stream_Buffer(s), data, sizeof(data)) != 0)
		goto out;

	if (s->pointer != s->buffer + sizeof(data))
		goto out;

	Stream_ResetPosition(s);

	if (s->pointer != s->buffer)
		goto out;

	Stream_Copy(s, d, sizeof(data));

	if (s->pointer != s->buffer + sizeof(data))
		goto out;

	if (d->pointer != d->buffer + sizeof(data))
		goto out;

	if (Stream_GetPosition(s) != Stream_GetPosition(d))
		goto out;

	if (memcmp(Stream_Buffer(s), data, sizeof(data)) != 0)
		goto out;

	if (memcmp(Stream_Buffer(d), data, sizeof(data)) != 0)
		goto out;

	rc = TRUE;
out:
	Stream_Free(s, TRUE);
	Stream_Free(d, TRUE);
	return rc;
}

WINPR_ATTR_NODISCARD
static BOOL TestStream_ReadUTF16(void)
{
	const UINT16 text[] = { 'T', 'e', 's', 't', 0x20ac, 0x0000 };
	const char expected[] = "Test"
	                        "\xE2\x82\xAC";
	const size_t textBytes = ARRAYSIZE(text) * sizeof(WCHAR);
	BOOL success = FALSE;
	BYTE* storage = calloc(1, 256);
	if (!storage)
		return FALSE;

	/* The heap allocation is aligned, so offsets 0 and 1 exercise aligned and
	 * deliberately unaligned UTF-16 wire positions. */
	for (size_t offset = 0; offset <= 1; offset++)
	{
		memset(storage, 0, 256);
		for (size_t x = 0; x < ARRAYSIZE(text); x++)
		{
			storage[offset + x * sizeof(WCHAR)] = (BYTE)(text[x] & 0xff);
			storage[offset + x * sizeof(WCHAR) + 1] = (BYTE)((text[x] >> 8) & 0xff);
		}

		wStream s = WINPR_C_ARRAY_INIT;
		Stream_StaticConstInit(&s, storage, 256);
		if (!Stream_SetPosition(&s, offset))
			goto out;

		size_t utfLength = 0;
		char* utf = Stream_Read_UTF16_String_As_UTF8(&s, ARRAYSIZE(text), &utfLength);
		if (!utf)
			goto out;
		const BOOL allocOk = (strcmp(utf, expected) == 0) && (utfLength == strlen(expected)) &&
		                     (Stream_GetPosition(&s) == offset + textBytes);
		free(utf);
		if (!allocOk)
			goto out;

		if (!Stream_SetPosition(&s, offset))
			goto out;
		char utfBuffer[64] = WINPR_C_ARRAY_INIT;
		const SSIZE_T rc = Stream_Read_UTF16_String_As_UTF8_Buffer(&s, ARRAYSIZE(text), utfBuffer,
		                                                           sizeof(utfBuffer));
		if ((rc != (SSIZE_T)strlen(expected)) || (strcmp(utfBuffer, expected) != 0) ||
		    (Stream_GetPosition(&s) != offset + textBytes))
			goto out;
	}

	success = TRUE;
out:
	if (!success)
		printf("UTF-16 stream deserialization failed\n");
	free(storage);
	return success;
}

WINPR_ATTR_NODISCARD
static BOOL TestStream_WriteUTF16(void)
{
	const char name[] = "UVC Camera (046d:0825)";
	const char channel[] = "usb-0000:00:07.0-3";
	const size_t length = strnlen(name, sizeof(name));
	BOOL success = FALSE;
	wStream* s = Stream_New(nullptr, 256);
	if (!s)
		return FALSE;

	/* Both an aligned RDPECAM header and an unaligned destination. */
	for (size_t offset = 1; offset <= 2; offset++)
	{
		for (size_t fill = 0; fill <= 1; fill++)
		{
			memset(Stream_Buffer(s), 0xAA, Stream_Capacity(s));
			if (!Stream_SetPosition(s, offset))
				goto out;
			const SSIZE_T rc =
			    Stream_Write_UTF16_String_From_UTF8(s, length + 1, name, length, (BOOL)fill);
			const size_t end = offset + (length + fill) * sizeof(WCHAR);
			if ((rc != (SSIZE_T)length) || (Stream_GetPosition(s) != end))
				goto out;
			Stream_Write(s, channel, strnlen(channel, sizeof(channel)) + 1);
			for (size_t i = 0; i < length; i++)
			{
				const BYTE* ptr = Stream_Buffer(s) + offset + i * sizeof(WCHAR);
				if ((ptr[0] != (BYTE)name[i]) || (ptr[1] != 0))
					goto out;
			}
			if (fill && ((Stream_Buffer(s)[end - 2] != 0) || (Stream_Buffer(s)[end - 1] != 0)))
				goto out;
			if (strncmp((const char*)Stream_Buffer(s) + end, channel, sizeof(channel)) != 0)
				goto out;
		}
	}

	/* Allow truncation. */
	Stream_ResetPosition(s);
	if (Stream_Write_UTF16_String_From_UTF8(s, 2, name, length, TRUE) != 2)
		goto out;

	const size_t pos = Stream_GetPosition(s);
	if (pos != 2 * sizeof(WCHAR))
		goto out;

	success = TRUE;
out:
	if (!success)
		printf("UTF-16 stream serialization failed\n");
	Stream_Free(s, TRUE);
	return success;
}

int TestStream(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);
	if (!TestStream_WriteUTF16())
		return 15;

	if (!TestStream_ReadUTF16())
		return 17;

	if (!TestStream_Create(200, FALSE))
		return 1;

	if (!TestStream_Create(200, TRUE))
		return 2;

	if (!TestStream_Extent(4096))
		return 3;

	if (!TestStream_Reading())
		return 4;

	if (!TestStream_New())
		return 5;

	if (!TestStream_Write())
		return 6;

	if (!TestStream_Seek())
		return 7;

	if (!TestStream_Rewind())
		return 8;

	if (!TestStream_Zero())
		return 9;

	if (!TestStream_Fill())
		return 10;

	if (!TestStream_Copy())
		return 11;

	if (!TestStream_Static())
		return 12;

	if (!TestStream_WriteAndRead(0x1234567890abcdef))
		return 13;

	for (size_t x = 0; x < 10; x++)
	{
		UINT64 val = 0;
		if (winpr_RAND(&val, sizeof(val)) < 0)
			return -1;
		if (!TestStream_WriteAndRead(val))
			return 14;
	}

	if (!TestStream_ExtentOverflow())
		return 16;
	return 0;
}
