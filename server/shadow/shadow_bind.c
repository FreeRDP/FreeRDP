/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * The host part of a /bind-address entry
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

#include <string.h>

#include "shadow_bind.h"

BOOL shadow_bind_address_host(const char* address, char* host, size_t size)
{
	if (!address || !host || (size == 0))
		return FALSE;
	host[0] = '\0';

	const char* start = address;
	size_t length = strlen(address);
	if (address[0] == '[')
	{
		const char* end = strchr(address, ']');
		if (!end || (end[1] != '\0'))
			return FALSE;
		start = address + 1;
		length = (size_t)(end - start);
		if (length == 0)
			return FALSE;
	}
	if (length >= size)
		return FALSE;
	(void)strncpy(host, start, length);
	host[length] = '\0';
	return TRUE;
}
