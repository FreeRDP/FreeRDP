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

#include "video_reassembly.h"

void video_reassembly_state_init(VIDEO_REASSEMBLY_STATE* state)
{
	WINPR_ASSERT(state);

	state->currentSample = 0;
	state->notifiedSample = 0;
	state->nextIndex = 1;
	state->packetsInSample = 0;
	state->sampleDone = TRUE;
}

/** @brief signal a network error at most once per sample number.
 *
 * The server answers the notification with a keyframe (MS-RDPEVOR 2.2.1.4),
 * repeating the request for the same sample adds nothing. */
WINPR_ATTR_NODISCARD
static BOOL video_reassembly_notify(VIDEO_REASSEMBLY_STATE* state, UINT32 sampleNumber)
{
	if (state->notifiedSample == sampleNumber)
		return FALSE;

	state->notifiedSample = sampleNumber;
	return TRUE;
}

WINPR_ATTR_NODISCARD
VIDEO_REASSEMBLY_ACTION video_reassembly_feed(VIDEO_REASSEMBLY_STATE* state, UINT16 packetIndex,
                                              UINT16 packetsInSample, UINT32 sampleNumber,
                                              BOOL* startNewSample, BOOL* networkError)
{
	WINPR_ASSERT(state);
	WINPR_ASSERT(startNewSample);
	WINPR_ASSERT(networkError);

	*startNewSample = FALSE;
	*networkError = FALSE;

	/* stale packet of a sample that already finished: too late to be of any use */
	if (sampleNumber < state->currentSample)
		return VIDEO_REASSEMBLY_DROP;

	if (sampleNumber != state->currentSample)
	{
		/* First packet seen of a new sample, check for losses at the boundary.
		 * MS-RDPEVOR 2.2.1.6: the first sample has SampleNumber 1, the number
		 * increases with every sample. */
		if (!state->sampleDone)
		{
			/* the previous sample is incomplete, its tail never arrived */
			*networkError = video_reassembly_notify(state, sampleNumber);
		}
		else if (sampleNumber != state->currentSample + 1)
		{
			/* one or more complete samples never arrived */
			*networkError = video_reassembly_notify(state, sampleNumber);
		}

		state->currentSample = sampleNumber;
		state->nextIndex = 1;
		state->packetsInSample = packetsInSample;
		state->sampleDone = FALSE;
	}

	if (state->sampleDone)
	{
		/* Late or duplicate packet of a sample that is already complete or was
		 * invalidated: the data is no longer needed. Dropping is safe, the buffer
		 * only ever holds bytes of the sample currently assembled in sequence. */
		return VIDEO_REASSEMBLY_DROP;
	}

	/* MS-RDPEVOR 2.2.1.6: CurrentPacketIndex is 1-based and increases until it
	 * reaches PacketsInSample, which is constant for one sample. */
	if ((packetsInSample == 0) || (packetIndex < 1) || (packetIndex > packetsInSample) ||
	    (packetsInSample != state->packetsInSample))
	{
		/* The packet metadata is malformed, the sample cannot be reassembled
		 * correctly: invalidate it and drop everything until the next sample. */
		state->sampleDone = TRUE;
		*networkError = video_reassembly_notify(state, sampleNumber);
		return VIDEO_REASSEMBLY_DROP;
	}

	if (packetIndex < state->nextIndex)
	{
		/* duplicate of a packet already in the buffer: dropping it keeps the
		 * sample intact */
		return VIDEO_REASSEMBLY_DROP;
	}

	if (packetIndex != state->nextIndex)
	{
		/* packetIndex > nextIndex: intermediate packets are missing, the bytes
		 * collected so far can never become a valid sample */
		state->sampleDone = TRUE;
		*networkError = video_reassembly_notify(state, sampleNumber);
		return VIDEO_REASSEMBLY_DROP;
	}

	/* in sequence */
	*startNewSample = (packetIndex == 1);
	state->nextIndex++;

	if (packetIndex == packetsInSample)
	{
		state->sampleDone = TRUE;
		return VIDEO_REASSEMBLY_COMPLETE;
	}

	return VIDEO_REASSEMBLY_APPEND;
}
