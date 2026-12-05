/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Licensing unit test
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

#include <winpr/crt.h>
#include <winpr/stream.h>

#include <freerdp/client.h>
#include <freerdp/license.h>

#include "../client.h"
#include "../license.h"
#include "../rdp.h"

static BOOL license_error_alert_recv(rdpLicense* license, UINT16 wMsgSize)
{
	BYTE packet[] = {
		0xff, 0x03, 0x00, 0x00, /* ERROR_ALERT, version 3.0, wMsgSize */
		0x07, 0x00, 0x00, 0x00, /* STATUS_VALID_CLIENT */
		0x02, 0x00, 0x00, 0x00, /* ST_NO_TRANSITION */
		0x04, 0x00, 0x00, 0x00  /* BB_ERROR_BLOB, length 0 */
	};
	packet[2] = WINPR_ASSERTING_INT_CAST(BYTE, wMsgSize & 0xff);
	packet[3] = WINPR_ASSERTING_INT_CAST(BYTE, wMsgSize >> 8);

	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticConstInit(&sbuffer, packet, sizeof(packet));
	return state_run_success(license_recv(license, s));
}

int TestLicense(WINPR_ATTR_UNUSED int argc, WINPR_ATTR_UNUSED char* argv[])
{
	int rc = -1;
	RDP_CLIENT_ENTRY_POINTS clientEntryPoints = WINPR_C_ARRAY_INIT;
	clientEntryPoints.Size = sizeof(RDP_CLIENT_ENTRY_POINTS);
	clientEntryPoints.Version = RDP_CLIENT_INTERFACE_VERSION;
	clientEntryPoints.ContextSize = sizeof(rdpClientContext);

	rdpContext* context = freerdp_client_context_new(&clientEntryPoints);
	if (!context)
		return -1;

	rdpLicense* license = license_get(context);
	if (!license)
		goto fail;

	/* A correctly sized ERROR_ALERT is accepted. */
	if (!license_error_alert_recv(license, 16))
	{
		(void)fprintf(stderr, "valid ERROR_ALERT was rejected\n");
		goto fail;
	}

	if (license_get_state(license) != LICENSE_STATE_COMPLETED)
	{
		(void)fprintf(stderr, "valid ERROR_ALERT did not complete licensing\n");
		goto fail;
	}

	/* wMsgSize includes the preamble and must cover the complete licensing packet. */
	if (license_error_alert_recv(license, 4))
	{
		(void)fprintf(stderr, "ERROR_ALERT with understated wMsgSize was accepted\n");
		goto fail;
	}
	if (license_error_alert_recv(license, 17))
	{
		(void)fprintf(stderr, "ERROR_ALERT with oversized wMsgSize was accepted\n");
		goto fail;
	}

	rc = 0;
fail:
	freerdp_client_context_free(context);
	return rc;
}
