/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Video Optimized Remoting Virtual Channel Extension
 *
 * Copyright 2026 Cao Mengxuan <caomengxuan666@gmail.com>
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
#include <string.h>

#include "../video_reassembly.h"

#define TAG "TestVideoReassembly"

#define CHECK(cond, msg)                                                           \
	do                                                                             \
	{                                                                              \
		if (!(cond))                                                               \
		{                                                                          \
			(void)fprintf(stderr, "%s: FAIL: %s (line %d)\n", TAG, msg, __LINE__); \
			return -1;                                                             \
		}                                                                          \
	} while (0)

/* Simulates the caller contract of video_VideoData: a sample buffer that
 * accepted packets are appended to, reset when a new sample starts and
 * consumed when a sample completes. */
typedef struct
{
	VIDEO_REASSEMBLY_STATE state;
	BYTE buffer[4096];
	size_t pos;
	BYTE completed[4096];
	size_t completedLen;
	unsigned completeCount;
	unsigned networkErrors;
	unsigned dropped;
} reassembly_harness;

static void harness_init(reassembly_harness* h)
{
	memset(h, 0, sizeof(*h));
	video_reassembly_state_init(&h->state);
}

static VIDEO_REASSEMBLY_ACTION harness_feed(reassembly_harness* h, UINT16 packetIndex,
                                            UINT16 packetsInSample, UINT32 sampleNumber, BYTE fill,
                                            size_t len)
{
	BOOL startNewSample = FALSE;
	BOOL networkError = FALSE;
	const VIDEO_REASSEMBLY_ACTION action = video_reassembly_feed(
	    &h->state, packetIndex, packetsInSample, sampleNumber, &startNewSample, &networkError);

	if (networkError)
		h->networkErrors++;

	if (action == VIDEO_REASSEMBLY_DROP)
	{
		h->dropped++;
		return action;
	}

	if (startNewSample)
		h->pos = 0;

	memset(h->buffer + h->pos, fill, len);
	h->pos += len;

	if (action == VIDEO_REASSEMBLY_COMPLETE)
	{
		h->completeCount++;
		h->completedLen = h->pos;
		memcpy(h->completed, h->buffer, h->pos);
		h->pos = 0;
	}

	return action;
}

static BOOL completed_is(const reassembly_harness* h, BYTE fill, size_t len)
{
	if (h->completedLen != len)
		return FALSE;
	for (size_t i = 0; i < len; i++)
	{
		if (h->completed[i] != fill)
			return FALSE;
	}
	return TRUE;
}

/* in-order packets must reassemble byte exact, without any network error */
static int test_normal_sequence(void)
{
	reassembly_harness h;
	harness_init(&h);

	CHECK(harness_feed(&h, 1, 3, 1, 'A', 10) == VIDEO_REASSEMBLY_APPEND, "packet 1/3 append");
	CHECK(harness_feed(&h, 2, 3, 1, 'B', 10) == VIDEO_REASSEMBLY_APPEND, "packet 2/3 append");
	CHECK(harness_feed(&h, 3, 3, 1, 'C', 10) == VIDEO_REASSEMBLY_COMPLETE, "packet 3/3 complete");
	CHECK(h.completeCount == 1, "one sample completed");
	CHECK(h.completedLen == 30, "sample has 30 bytes");
	CHECK(h.networkErrors == 0, "no network error for in-order sequence");
	CHECK(h.dropped == 0, "nothing dropped");

	/* single packet sample */
	CHECK(harness_feed(&h, 1, 1, 2, 'D', 5) == VIDEO_REASSEMBLY_COMPLETE, "1/1 completes");
	CHECK(completed_is(&h, 'D', 5), "single packet sample bytes intact");
	CHECK(h.networkErrors == 0, "still no network error");
	return 0;
}

/* the core regression: bytes of a truncated sample must not leak into the next one */
static int test_missing_tail_no_residue_leak(void)
{
	reassembly_harness h;
	harness_init(&h);

	CHECK(harness_feed(&h, 1, 3, 1, 'A', 10) == VIDEO_REASSEMBLY_APPEND, "sample 1 head accepted");
	/* packets 2/3 and 3/3 of sample 1 are lost */

	/* the head of sample 2 reveals the loss */
	CHECK(harness_feed(&h, 1, 2, 2, 'B', 10) == VIDEO_REASSEMBLY_APPEND, "sample 2 head accepted");
	CHECK(h.networkErrors == 1, "missing tail detected at sample boundary");
	CHECK(harness_feed(&h, 2, 2, 2, 'C', 10) == VIDEO_REASSEMBLY_COMPLETE, "sample 2 completes");

	/* pre-fix the residue of sample 1 was prepended: "AAAAAAAAAA" + "BB.." + "CC.." */
	CHECK(h.completedLen == 20, "sample 2 must not contain residue of sample 1");
	CHECK(h.completed[0] == 'B' && h.completed[10] == 'C', "sample 2 bytes are BB..CC..");
	return 0;
}

/* a gap inside the sample invalidates it, the remainder is dropped silently */
static int test_missing_middle_packet(void)
{
	reassembly_harness h;
	harness_init(&h);

	CHECK(harness_feed(&h, 1, 3, 1, 'A', 10) == VIDEO_REASSEMBLY_APPEND, "packet 1/3 append");
	CHECK(harness_feed(&h, 3, 3, 1, 'C', 10) == VIDEO_REASSEMBLY_DROP,
	      "packet 3/3 after gap dropped");
	CHECK(h.networkErrors == 1, "gap detected");
	CHECK(h.completeCount == 0, "broken sample never completes");

	/* the rest of the broken sample is dropped without further notifications */
	CHECK(harness_feed(&h, 2, 3, 1, 'B', 10) == VIDEO_REASSEMBLY_DROP, "late packet dropped");
	CHECK(h.networkErrors == 1, "network error signaled at most once per sample");

	/* recovery: the next sample assembles cleanly */
	CHECK(harness_feed(&h, 1, 1, 2, 'D', 7) == VIDEO_REASSEMBLY_COMPLETE, "next sample completes");
	CHECK(completed_is(&h, 'D', 7), "next sample bytes intact");
	CHECK(h.networkErrors == 1, "no additional error for clean sample");
	return 0;
}

/* the head of a sample never arrives */
static int test_missing_sample_head(void)
{
	reassembly_harness h;
	harness_init(&h);

	CHECK(harness_feed(&h, 2, 3, 1, 'B', 10) == VIDEO_REASSEMBLY_DROP, "headless start dropped");
	CHECK(h.networkErrors == 1, "missing head detected");
	CHECK(harness_feed(&h, 3, 3, 1, 'C', 10) == VIDEO_REASSEMBLY_DROP,
	      "tail of broken sample dropped");
	CHECK(h.networkErrors == 1, "still only one notification");
	CHECK(h.completeCount == 0, "nothing completed");
	return 0;
}

/* out of range and inconsistent metadata is malformed, MS-RDPEVOR 2.2.1.6 */
static int test_out_of_range_index(void)
{
	reassembly_harness h;
	harness_init(&h);

	/* index 0 */
	CHECK(harness_feed(&h, 0, 3, 1, 'A', 10) == VIDEO_REASSEMBLY_DROP, "index 0 dropped");
	CHECK(h.networkErrors == 1, "malformed index detected");
	CHECK(h.completeCount == 0, "nothing completed");

	/* index beyond PacketsInSample */
	CHECK(harness_feed(&h, 5, 3, 2, 'A', 10) == VIDEO_REASSEMBLY_DROP, "index 5/3 dropped");
	CHECK(h.completeCount == 0, "nothing completed");

	/* PacketsInSample 0 */
	CHECK(harness_feed(&h, 1, 0, 3, 'A', 10) == VIDEO_REASSEMBLY_DROP, "total 0 dropped");
	CHECK(h.completeCount == 0, "nothing completed");

	/* inconsistent PacketsInSample within one sample */
	harness_init(&h);
	CHECK(harness_feed(&h, 1, 3, 1, 'A', 10) == VIDEO_REASSEMBLY_APPEND, "head accepted");
	CHECK(harness_feed(&h, 2, 4, 1, 'B', 10) == VIDEO_REASSEMBLY_DROP,
	      "inconsistent total dropped");
	CHECK(h.networkErrors == 1, "inconsistent total detected");
	CHECK(h.completeCount == 0, "nothing completed");
	return 0;
}

/* duplicates carry no new data, dropping them must not corrupt the sample */
static int test_duplicate_packets(void)
{
	reassembly_harness h;
	harness_init(&h);

	CHECK(harness_feed(&h, 1, 3, 1, 'A', 10) == VIDEO_REASSEMBLY_APPEND, "packet 1/3 append");
	CHECK(harness_feed(&h, 1, 3, 1, 'A', 10) == VIDEO_REASSEMBLY_DROP, "dup of head dropped");
	CHECK(harness_feed(&h, 2, 3, 1, 'B', 10) == VIDEO_REASSEMBLY_APPEND, "packet 2/3 append");
	CHECK(harness_feed(&h, 2, 3, 1, 'B', 10) == VIDEO_REASSEMBLY_DROP, "dup dropped");
	CHECK(harness_feed(&h, 3, 3, 1, 'C', 10) == VIDEO_REASSEMBLY_COMPLETE, "completes in sequence");
	CHECK(h.completedLen == 30, "sample has exactly 30 bytes, no duplication");
	CHECK(h.networkErrors == 0, "duplicates are not an error");

	/* retransmitted packets of a finished sample */
	CHECK(harness_feed(&h, 3, 3, 1, 'C', 10) == VIDEO_REASSEMBLY_DROP, "late dup dropped");
	CHECK(harness_feed(&h, 1, 3, 1, 'A', 10) == VIDEO_REASSEMBLY_DROP, "stale restart dropped");
	CHECK(h.completeCount == 1, "no double completion");
	CHECK(h.networkErrors == 0, "still no error");
	return 0;
}

/* whole samples lost: SampleNumber gap must be detected, MS-RDPEVOR 2.2.1.6 */
static int test_sample_number_gap(void)
{
	reassembly_harness h;
	harness_init(&h);

	CHECK(harness_feed(&h, 1, 1, 1, 'A', 5) == VIDEO_REASSEMBLY_COMPLETE, "sample 1 completes");
	CHECK(h.networkErrors == 0, "no error yet");

	/* sample 2 never arrives */
	CHECK(harness_feed(&h, 1, 1, 3, 'C', 5) == VIDEO_REASSEMBLY_COMPLETE, "sample 3 completes");
	CHECK(h.networkErrors == 1, "sample number gap detected");
	CHECK(completed_is(&h, 'C', 5), "sample 3 bytes intact");
	return 0;
}

/* MS-RDPEVOR 2.2.1.6: the first sample of a presentation has SampleNumber 1 */
static int test_first_sample_not_one(void)
{
	reassembly_harness h;
	harness_init(&h);

	CHECK(harness_feed(&h, 1, 1, 4, 'A', 5) == VIDEO_REASSEMBLY_COMPLETE, "sample 4 completes");
	CHECK(h.networkErrors == 1, "missing initial samples detected");
	return 0;
}

static int test_stale_sample_dropped(void)
{
	reassembly_harness h;
	harness_init(&h);

	CHECK(harness_feed(&h, 1, 1, 1, 'A', 5) == VIDEO_REASSEMBLY_COMPLETE, "sample 1 completes");
	CHECK(harness_feed(&h, 1, 1, 2, 'B', 5) == VIDEO_REASSEMBLY_COMPLETE, "sample 2 completes");
	CHECK(harness_feed(&h, 1, 1, 1, 'A', 5) == VIDEO_REASSEMBLY_DROP, "stale sample dropped");
	CHECK(h.completeCount == 2, "no extra completion");
	CHECK(h.networkErrors == 0, "stale packet is not an error");
	return 0;
}

int TestVideoReassembly(int argc, char* argv[])
{
	(void)argc;
	(void)argv;

	int rc = 0;
	rc |= test_normal_sequence();
	rc |= test_missing_tail_no_residue_leak();
	rc |= test_missing_middle_packet();
	rc |= test_missing_sample_head();
	rc |= test_out_of_range_index();
	rc |= test_duplicate_packets();
	rc |= test_sample_number_gap();
	rc |= test_first_sample_not_one();
	rc |= test_stale_sample_dropped();

	if (rc == 0)
		(void)printf("%s: all tests passed\n", TAG);
	return rc;
}
