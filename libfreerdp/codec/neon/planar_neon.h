/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * RDP6 Planar Codec: NEON optimizations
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
#ifndef FREERDP_LIB_CODEC_NEON_PLANAR_NEON_H
#define FREERDP_LIB_CODEC_NEON_PLANAR_NEON_H

#include <winpr/sysinfo.h>

#include <freerdp/api.h>

#include "../planar_decode.h"

FREERDP_LOCAL void planar_init_neon_int(PLANAR_DECODE_FUNCTIONS* WINPR_RESTRICT decode);
static inline void planar_init_neon(PLANAR_DECODE_FUNCTIONS* WINPR_RESTRICT decode)
{
	if (!IsProcessorFeaturePresent(PF_ARM_NEON_INSTRUCTIONS_AVAILABLE))
		return;

	planar_init_neon_int(decode);
}

#endif /* FREERDP_LIB_CODEC_NEON_PLANAR_NEON_H */
