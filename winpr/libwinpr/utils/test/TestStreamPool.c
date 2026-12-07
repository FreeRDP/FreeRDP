
#include <winpr/crt.h>
#include <winpr/stream.h>
#include <winpr/collections.h>

#define BUFFER_SIZE 16384

static BOOL TestStreamPool_StaticShrink(void)
{
	const size_t limit = TEST_STREAMPOOL_SIZE_LIMIT;
	const size_t extra = 4096;

	if (limit > SIZE_MAX - extra)
		return FALSE;

	const size_t big_size = limit + extra;
	BYTE* backing = malloc(big_size);
	wStream staticStream = WINPR_C_ARRAY_INIT;
	wStream* s = &staticStream;
	wStreamPool* pool = nullptr;
	BYTE* converted = nullptr;
	BOOL success = FALSE;

	if (!backing)
		return FALSE;

	memset(backing, 0x5a, big_size);
	for (size_t i = 0; i < 256; i++)
		backing[i] = (BYTE)i;

	Stream_StaticInit(s, backing, big_size);
	pool = StreamPool_New(TRUE, BUFFER_SIZE);
	if (!pool)
		goto out;

	StreamPool_Return(pool, s);

	if (s->isOwner && (Stream_Buffer(s) != backing))
		converted = Stream_Buffer(s);

	if (converted && (Stream_Capacity(s) == limit) && (Stream_Length(s) == limit) &&
	    (memcmp(Stream_Buffer(s), backing, 256) == 0))
		success = TRUE;

	/* The pool entry does not own the static stream object, so clearing it
	 * will not release the converted buffer. Release that buffer manually. */
	StreamPool_Clear(pool);
	free(converted);

out:
	StreamPool_Free(pool);
	free(backing);
	return success;
}

int TestStreamPool(int argc, char* argv[])
{
	wStream* s[5] = WINPR_C_ARRAY_INIT;
	char buffer[8192] = WINPR_C_ARRAY_INIT;

	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	wStreamPool* pool = StreamPool_New(TRUE, BUFFER_SIZE);

	s[0] = StreamPool_Take(pool, 0);
	s[1] = StreamPool_Take(pool, 0);
	s[2] = StreamPool_Take(pool, 0);

	printf("%s\n", StreamPool_GetStatistics(pool, buffer, sizeof(buffer)));

	Stream_Release(s[0]);
	Stream_Release(s[1]);
	Stream_Release(s[2]);

	printf("%s\n", StreamPool_GetStatistics(pool, buffer, sizeof(buffer)));

	s[3] = StreamPool_Take(pool, 0);
	s[4] = StreamPool_Take(pool, 0);

	printf("%s\n", StreamPool_GetStatistics(pool, buffer, sizeof(buffer)));

	Stream_Release(s[3]);
	Stream_Release(s[4]);

	printf("%s\n", StreamPool_GetStatistics(pool, buffer, sizeof(buffer)));

	s[2] = StreamPool_Take(pool, 0);
	s[3] = StreamPool_Take(pool, 0);
	s[4] = StreamPool_Take(pool, 0);

	printf("%s\n", StreamPool_GetStatistics(pool, buffer, sizeof(buffer)));

	Stream_AddRef(s[2]);

	Stream_AddRef(s[3]);
	Stream_AddRef(s[3]);

	Stream_AddRef(s[4]);
	Stream_AddRef(s[4]);
	Stream_AddRef(s[4]);

	Stream_Release(s[2]);
	Stream_Release(s[2]);

	Stream_Release(s[3]);
	Stream_Release(s[3]);
	Stream_Release(s[3]);

	Stream_Release(s[4]);
	Stream_Release(s[4]);
	Stream_Release(s[4]);
	Stream_Release(s[4]);

	printf("%s\n", StreamPool_GetStatistics(pool, buffer, sizeof(buffer)));

	s[2] = StreamPool_Take(pool, 0);
	s[3] = StreamPool_Take(pool, 0);
	s[4] = StreamPool_Take(pool, 0);

	printf("%s\n", StreamPool_GetStatistics(pool, buffer, sizeof(buffer)));

	Stream_Release(s[2]);
	Stream_Release(s[3]);
	Stream_Release(s[4]);

	StreamPool_Free(pool);

	if (!TestStreamPool_StaticShrink())
		return 1;

	return 0;
}
