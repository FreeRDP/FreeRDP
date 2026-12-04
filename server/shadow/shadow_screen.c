/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 *
 * Copyright 2014 Marc-Andre Moreau <marcandre.moreau@gmail.com>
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

#include <freerdp/config.h>

#include <winpr/assert.h>

#include "shadow_surface.h"

#include "shadow_screen.h"
#include "shadow_lobby.h"

/* The surface coordinate domain is the framebuffer the clients see. In legacy
 * single-monitor mode it is also the capture domain of the selected monitor,
 * so the surface keeps that monitor's physical origin. A virtual-screen
 * surface is normalized to the bounding rectangle of the monitor topology:
 * framebuffer coordinate (0,0) is virtualScreen(left,top), which can itself
 * be negative in physical desktop coordinates. */
WINPR_ATTR_NODISCARD
static BOOL shadow_screen_surface_geometry(rdpShadowServer* server, UINT16* x, UINT16* y,
                                           UINT32* width, UINT32* height)
{
	WINPR_ASSERT(server);
	WINPR_ASSERT(server->subsystem);
	WINPR_ASSERT(x);
	WINPR_ASSERT(y);
	WINPR_ASSERT(width);
	WINPR_ASSERT(height);

	rdpShadowSubsystem* subsystem = server->subsystem;
	const MONITOR_DEF* monitor = nullptr;
	INT64 surfaceX = 0;
	INT64 surfaceY = 0;

	if (subsystem->useVirtualScreen)
	{
		monitor = &subsystem->virtualScreen;
	}
	else
	{
		WINPR_ASSERT(subsystem->selectedMonitor < ARRAYSIZE(subsystem->monitors));
		monitor = &subsystem->monitors[subsystem->selectedMonitor];
		surfaceX = monitor->left;
		surfaceY = monitor->top;
	}

	WINPR_ASSERT(monitor);
	const INT64 surfaceWidth = (INT64)monitor->right - monitor->left + 1;
	const INT64 surfaceHeight = (INT64)monitor->bottom - monitor->top + 1;

	if ((surfaceX < 0) || (surfaceX > UINT16_MAX) || (surfaceY < 0) || (surfaceY > UINT16_MAX) ||
	    (surfaceWidth < 1) || (surfaceWidth > UINT16_MAX) || (surfaceHeight < 1) ||
	    (surfaceHeight > UINT16_MAX))
		return FALSE;

	*x = (UINT16)surfaceX;
	*y = (UINT16)surfaceY;
	*width = (UINT32)surfaceWidth;
	*height = (UINT32)surfaceHeight;
	return TRUE;
}

rdpShadowScreen* shadow_screen_new(rdpShadowServer* server)
{
	WINPR_ASSERT(server);
	WINPR_ASSERT(server->subsystem);

	rdpShadowScreen* screen = (rdpShadowScreen*)calloc(1, sizeof(rdpShadowScreen));

	if (!screen)
		goto fail;

	screen->server = server;

	{
		if (!InitializeCriticalSectionAndSpinCount(&(screen->lock), 4000))
			goto fail;

		region16_init(&(screen->invalidRegion));

		{
			UINT16 x = 0;
			UINT16 y = 0;
			UINT32 width = 0;
			UINT32 height = 0;

			if (!shadow_screen_surface_geometry(server, &x, &y, &width, &height))
				goto fail;

			screen->width = width;
			screen->height = height;

			screen->primary = shadow_surface_new(server, x, y, width, height);

			if (!screen->primary)
				goto fail;

			server->surface = screen->primary;

			screen->lobby = shadow_surface_new(server, x, y, width, height);
		}
	}

	if (!screen->lobby)
		goto fail;

	server->lobby = screen->lobby;

	if (!shadow_client_init_lobby(server))
		goto fail;

	return screen;

fail:
	WINPR_PRAGMA_DIAG_PUSH
	WINPR_PRAGMA_DIAG_IGNORED_MISMATCHED_DEALLOC
	shadow_screen_free(screen);
	WINPR_PRAGMA_DIAG_POP

	return nullptr;
}

void shadow_screen_free(rdpShadowScreen* screen)
{
	if (!screen)
		return;

	DeleteCriticalSection(&(screen->lock));

	region16_uninit(&(screen->invalidRegion));

	if (screen->primary)
	{
		shadow_surface_free(screen->primary);
		screen->primary = nullptr;
	}

	if (screen->lobby)
	{
		shadow_surface_free(screen->lobby);
		screen->lobby = nullptr;
	}

	free(screen);
}

BOOL shadow_screen_resize(rdpShadowScreen* screen)
{
	if (!screen)
		return FALSE;

	WINPR_ASSERT(screen->server);

	UINT16 x = 0;
	UINT16 y = 0;
	UINT32 width = 0;
	UINT32 height = 0;

	if (!shadow_screen_surface_geometry(screen->server, &x, &y, &width, &height))
		return FALSE;

	if (shadow_surface_resize(screen->primary, x, y, width, height) &&
	    shadow_surface_resize(screen->lobby, x, y, width, height))
	{
		if (((UINT32)width != screen->width) || ((UINT32)height != screen->height))
		{
			/* screen size is changed. Store new size and reinit lobby */
			screen->width = (UINT32)width;
			screen->height = (UINT32)height;
			return shadow_client_init_lobby(screen->server);
		}
		return TRUE;
	}

	return FALSE;
}
