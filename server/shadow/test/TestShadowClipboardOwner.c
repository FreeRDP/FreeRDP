/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * A client's clipboard is closed by the code that opened it
 *
 * Copyright 2026 Cong Zhang <congzhangzh@gmail.com>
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
#include <stdlib.h>

#include "../shadow.h"
#include "../shadow_cliprdr.h"

#define CHECK(cond)                                                          \
	do                                                                       \
	{                                                                        \
		if (!(cond))                                                         \
		{                                                                    \
			(void)fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond); \
			return -1;                                                       \
		}                                                                    \
	} while (0)

static int stops = 0;

static UINT stop(WINPR_ATTR_UNUSED CliprdrServerContext* context)
{
	stops++;
	return CHANNEL_RC_OK;
}

static int owners(rdpShadowClient* client)
{
	int subsystems = 0; /* what a subsystem's own clipboard keeps in custom */
	CliprdrServerContext* cliprdr = calloc(1, sizeof(CliprdrServerContext));
	CHECK(cliprdr);
	cliprdr->Stop = stop;
	client->cliprdr = cliprdr;

	/* the subsystem's: it still needs the channel, and finds it here */
	cliprdr->custom = &subsystems;
	shadow_client_cliprdr_uninit(client);
	CHECK(stops == 0);
	CHECK(client->cliprdr == cliprdr);

	/* the shared one: stopped, freed, and gone from the client */
	cliprdr->custom = client;
	shadow_client_cliprdr_uninit(client);
	CHECK(stops == 1);
	CHECK(!client->cliprdr);
	return 0;
}

int TestShadowClipboardOwner(WINPR_ATTR_UNUSED int argc, WINPR_ATTR_UNUSED char* argv[])
{
	int rc = -1;
	rdpShadowSubsystem subsystem = WINPR_C_ARRAY_INIT;
	rdpShadowServer server = WINPR_C_ARRAY_INIT;
	server.subsystem = &subsystem;
	subsystem.server = &server;
	server.clipboard = shadow_clipboard_new(&server);
	rdpShadowClient* client = calloc(1, sizeof(rdpShadowClient));
	if (server.clipboard && client)
	{
		client->server = &server;
		client->subsystem = &subsystem;
		rc = owners(client);
	}
	free(client);
	shadow_clipboard_free(server.clipboard);
	return rc;
}
