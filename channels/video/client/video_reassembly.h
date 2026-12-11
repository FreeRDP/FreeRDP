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

#ifndef FREERDP_CHANNEL_VIDEO_CLIENT_REASSEMBLY_H
#define FREERDP_CHANNEL_VIDEO_CLIENT_REASSEMBLY_H

#include <winpr/wtypes.h>
#include <winpr/assert.h>

#ifdef __cplusplus
extern "C"
{
#endif

	/** @brief action the caller must perform for a received TSMM_VIDEO_DATA packet */
	typedef enum
	{
		VIDEO_REASSEMBLY_DROP,    /**< discard the packet payload */
		VIDEO_REASSEMBLY_APPEND,  /**< append the packet payload to the sample buffer */
		VIDEO_REASSEMBLY_COMPLETE /**< append the payload, the sample is complete afterwards */
	} VIDEO_REASSEMBLY_ACTION;

	/** @brief reassembly state for the fragmented samples of one presentation.
	 *
	 * MS-RDPEVOR 2.2.1.6: a sample is split into packets indexed 1..PacketsInSample,
	 * SampleNumber starts at 1 and increases with every sample. */
	typedef struct
	{
		UINT32 currentSample;   /**< sample currently assembled (0 = none yet) */
		UINT32 notifiedSample;  /**< sample a network error was last signaled for */
		UINT16 nextIndex;       /**< next expected packet index within currentSample */
		UINT16 packetsInSample; /**< total packet count of currentSample */
		BOOL sampleDone;        /**< currentSample complete or invalidated */
	} VIDEO_REASSEMBLY_STATE;

	void video_reassembly_state_init(VIDEO_REASSEMBLY_STATE* state);

	/** @brief feed one received packet into the reassembly state machine.
	 *
	 * @param state the reassembly state of the presentation
	 * @param packetIndex TSMM_VIDEO_DATA CurrentPacketIndex
	 * @param packetsInSample TSMM_VIDEO_DATA PacketsInSample
	 * @param sampleNumber TSMM_VIDEO_DATA SampleNumber
	 * @param startNewSample set to TRUE if the caller must reset the sample buffer
	 *                       before appending this packet
	 * @param networkError set to TRUE if missing or out-of-order packets were detected
	 *                     and the client should send a TSMM_CLIENT_NOTIFICATION of type
	 *                     NETWORK_ERROR (MS-RDPEVOR 2.2.1.4)
	 * @return the action the caller must perform for this packet
	 */
	WINPR_ATTR_NODISCARD
	VIDEO_REASSEMBLY_ACTION video_reassembly_feed(VIDEO_REASSEMBLY_STATE* state, UINT16 packetIndex,
	                                              UINT16 packetsInSample, UINT32 sampleNumber,
	                                              BOOL* startNewSample, BOOL* networkError);

#ifdef __cplusplus
}
#endif

#endif /* FREERDP_CHANNEL_VIDEO_CLIENT_REASSEMBLY_H */
