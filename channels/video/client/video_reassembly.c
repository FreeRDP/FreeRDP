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

WINPR_ATTR_NODISCARD
VIDEO_REASSEMBLY_ACTION video_reassembly_feed(WINPR_ATTR_UNUSED VIDEO_REASSEMBLY_STATE* state,
                                              UINT16 packetIndex, UINT16 packetsInSample,
                                              WINPR_ATTR_UNUSED UINT32 sampleNumber,
                                              BOOL* startNewSample, BOOL* networkError)
{
	WINPR_ASSERT(state);
	WINPR_ASSERT(startNewSample);
	WINPR_ASSERT(networkError);

	*startNewSample = FALSE;
	*networkError = FALSE;

	if (packetIndex == packetsInSample)
		return VIDEO_REASSEMBLY_COMPLETE;

	return VIDEO_REASSEMBLY_APPEND;
}
