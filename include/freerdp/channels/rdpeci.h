/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Core Input Virtual Channel Extension [MS-RDPECI]
 *
 * Copyright 2026 FreeRDP contributors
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

#ifndef FREERDP_CHANNEL_RDPECI_H
#define FREERDP_CHANNEL_RDPECI_H

#include <freerdp/api.h>
#include <freerdp/types.h>

/** @since version 3.35.0 */
#define RDPECI_CHANNEL_NAME "rdpeci"
/** @since version 3.35.0 */
#define RDPECI_DVC_CHANNEL_NAME "Microsoft::Windows::RDS::CoreInput"

/** [MS-RDPECI] 2.2.2.1 RDP_CORE_INPUT_HEADER::signature
 *  @since version 3.35.0 */
#define RDPECI_SIGNATURE 0x03
/** [MS-RDPECI] 2.2.2.1, the header's size in bytes
 *  @since version 3.35.0 */
#define RDPECI_HEADER_SIZE 4
/** [MS-RDPECI] 2.2.3.1 RDP_CORE_INPUT_PROTOCOL_VERSION_100
 *  @since version 3.35.0 */
#define RDPECI_PROTOCOL_VERSION_100 0x0100

#ifdef __cplusplus
extern "C"
{
#endif

	/** [MS-RDPECI] 2.2.2.1 RDP_CORE_INPUT_HEADER::pduType
	 *  @since version 3.35.0 */
	typedef enum
	{
		RDPECI_PDUTYPE_CS_INIT_REQUEST = 0x01,
		RDPECI_PDUTYPE_SC_INIT_RESPONSE = 0x02,
		RDPECI_PDUTYPE_CS_KEYBOARD_AND_MOUSE_INPUT = 0x03
	} RDPECI_PDUTYPE;

#ifdef __cplusplus
}
#endif

#endif /* FREERDP_CHANNEL_RDPECI_H */
