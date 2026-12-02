/**
 * WinPR: Windows Portable Runtime
 * Publisher/Subscriber Pattern
 *
 * Copyright 2012 Marc-Andre Moreau <marcandre.moreau@gmail.com>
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

#include <winpr/config.h>

#include <winpr/crt.h>

#include <winpr/collections.h>

#include "../log.h"
#define TAG WINPR_TAG("pubsub")

/**
 * Events (C# Programming Guide)
 * http://msdn.microsoft.com/en-us/library/awbftdfh.aspx
 */

typedef struct
{
	pEventHandlerInvoker invokers[MAX_EVENT_HANDLERS];
} wEventTypeInvokers;

struct s_wPubSub
{
	CRITICAL_SECTION lock;
	BOOL synchronized;

	size_t size;
	size_t count;
	wEventType* events;
	wEventTypeInvokers* invokers;
};

/**
 * Properties
 */

wEventType* PubSub_GetEventTypes(wPubSub* pubSub, size_t* count)
{
	WINPR_ASSERT(pubSub);
	if (count)
		*count = pubSub->count;

	return pubSub->events;
}

/**
 * Methods
 */

void PubSub_Lock(wPubSub* pubSub)
{
	WINPR_ASSERT(pubSub);
	if (pubSub->synchronized)
		EnterCriticalSection(&pubSub->lock);
}

void PubSub_Unlock(wPubSub* pubSub)
{
	WINPR_ASSERT(pubSub);
	if (pubSub->synchronized)
		LeaveCriticalSection(&pubSub->lock);
}

static wEventType* pubsub_find_event_type(wPubSub* pubSub, const char* EventName, size_t* pIndex)
{
	wEventType* event = nullptr;

	WINPR_ASSERT(pubSub);
	WINPR_ASSERT(EventName);
	for (size_t index = 0; index < pubSub->count; index++)
	{
		if (strcmp(pubSub->events[index].EventName, EventName) == 0)
		{
			event = &(pubSub->events[index]);
			if (pIndex)
				*pIndex = index;
			break;
		}
	}

	return event;
}

wEventType* PubSub_FindEventType(wPubSub* pubSub, const char* EventName)
{
	return pubsub_find_event_type(pubSub, EventName, nullptr);
}

void PubSub_AddEventTypes(wPubSub* pubSub, wEventType* events, size_t count)
{
	WINPR_ASSERT(pubSub);
	WINPR_ASSERT(events || (count == 0));
	if (pubSub->synchronized)
		PubSub_Lock(pubSub);

	const size_t required = pubSub->count + count;
	WINPR_ASSERT((required >= pubSub->count) && (required >= count));

	if (required >= pubSub->size)
	{
		size_t new_size = pubSub->size;
		do
		{
			WINPR_ASSERT(new_size <= SIZE_MAX - 128ull);
			new_size += 128ull;
		} while (new_size <= required);

		wEventType* new_event = (wEventType*)realloc(pubSub->events, new_size * sizeof(wEventType));
		if (!new_event)
			goto fail;
		pubSub->events = new_event;

		wEventTypeInvokers* new_invokers =
		    (wEventTypeInvokers*)realloc(pubSub->invokers, new_size * sizeof(wEventTypeInvokers));
		if (!new_invokers)
			goto fail;
		ZeroMemory(&new_invokers[pubSub->size],
		           (new_size - pubSub->size) * sizeof(wEventTypeInvokers));
		pubSub->invokers = new_invokers;
		pubSub->size = new_size;
	}

	CopyMemory(&pubSub->events[pubSub->count], events, count * sizeof(wEventType));
	ZeroMemory(&pubSub->invokers[pubSub->count], count * sizeof(wEventTypeInvokers));
	pubSub->count += count;

fail:
	if (pubSub->synchronized)
		PubSub_Unlock(pubSub);
}

static int pubsub_subscribe_internal(wPubSub* pubSub, const char* EventName,
                                     pEventHandler EventHandler, pEventHandlerInvoker invoker)
{
	wEventType* event = nullptr;
	size_t eventIndex = 0;
	int status = -1;
	WINPR_ASSERT(pubSub);

	if (pubSub->synchronized)
		PubSub_Lock(pubSub);

	event = pubsub_find_event_type(pubSub, EventName, &eventIndex);

	if (event)
	{
		status = 0;

		if (event->EventHandlerCount < MAX_EVENT_HANDLERS)
		{
			const size_t slot = event->EventHandlerCount++;
			event->EventHandlers[slot] = EventHandler;
			pubSub->invokers[eventIndex].invokers[slot] = invoker;
		}
		else
			status = -1;
	}

	if (pubSub->synchronized)
		PubSub_Unlock(pubSub);

	return status;
}

int PubSub_Subscribe(wPubSub* pubSub, const char* EventName, ...)
{
	WINPR_ASSERT(pubSub);

	va_list ap = WINPR_C_ARRAY_INIT;
	va_start(ap, EventName);
	pEventHandler EventHandler = va_arg(ap, pEventHandler);
	va_end(ap);

	return pubsub_subscribe_internal(pubSub, EventName, EventHandler, nullptr);
}

int PubSub_SubscribeEx(wPubSub* pubSub, const char* EventName, const void* handler,
                       size_t handlerSize, pEventHandlerInvoker invoker)
{
	pEventHandler EventHandler = nullptr;
	WINPR_ASSERT(pubSub);
	WINPR_ASSERT(EventName);

	if (!handler || (handlerSize != sizeof(EventHandler)))
		return -1;

	memcpy((void*)&EventHandler, handler, sizeof(EventHandler));
	return pubsub_subscribe_internal(pubSub, EventName, EventHandler, invoker);
}

static int pubsub_unsubscribe_internal(wPubSub* pubSub, const char* EventName,
                                       pEventHandler EventHandler)
{
	wEventType* event = nullptr;
	size_t eventIndex = 0;
	int status = -1;
	WINPR_ASSERT(pubSub);
	WINPR_ASSERT(EventName);

	if (pubSub->synchronized)
		PubSub_Lock(pubSub);

	event = pubsub_find_event_type(pubSub, EventName, &eventIndex);

	if (event)
	{
		status = 0;

		for (size_t index = 0; index < event->EventHandlerCount; index++)
		{
			if (event->EventHandlers[index] == EventHandler)
			{
				event->EventHandlers[index] = nullptr;
				event->EventHandlerCount--;
				MoveMemory((void*)&event->EventHandlers[index],
				           (void*)&event->EventHandlers[index + 1],
				           (MAX_EVENT_HANDLERS - index - 1) * sizeof(pEventHandler));
				event->EventHandlers[MAX_EVENT_HANDLERS - 1] = nullptr;
				MoveMemory((void*)&pubSub->invokers[eventIndex].invokers[index],
				           (void*)&pubSub->invokers[eventIndex].invokers[index + 1],
				           (MAX_EVENT_HANDLERS - index - 1) * sizeof(pEventHandlerInvoker));
				pubSub->invokers[eventIndex].invokers[MAX_EVENT_HANDLERS - 1] = nullptr;
				status = 1;
			}
		}
	}

	if (pubSub->synchronized)
		PubSub_Unlock(pubSub);

	return status;
}

int PubSub_Unsubscribe(wPubSub* pubSub, const char* EventName, ...)
{
	WINPR_ASSERT(pubSub);
	WINPR_ASSERT(EventName);

	va_list ap = WINPR_C_ARRAY_INIT;
	va_start(ap, EventName);
	pEventHandler EventHandler = va_arg(ap, pEventHandler);
	va_end(ap);

	return pubsub_unsubscribe_internal(pubSub, EventName, EventHandler);
}

int PubSub_UnsubscribeEx(wPubSub* pubSub, const char* EventName, const void* handler,
                         size_t handlerSize)
{
	pEventHandler EventHandler = nullptr;
	WINPR_ASSERT(pubSub);
	WINPR_ASSERT(EventName);

	if (!handler || (handlerSize != sizeof(EventHandler)))
		return -1;

	memcpy((void*)&EventHandler, handler, sizeof(EventHandler));
	return pubsub_unsubscribe_internal(pubSub, EventName, EventHandler);
}

int PubSub_OnEvent(wPubSub* pubSub, const char* EventName, void* context, const wEventArgs* e)
{
	WINPR_ASSERT(pubSub);
	WINPR_ASSERT(EventName);
	WINPR_ASSERT(e);

	if (!pubSub)
	{
		WLog_ERR(TAG, "pubSub(%s)=nullptr!", EventName);
		return -1;
	}

	if (pubSub->synchronized)
		PubSub_Lock(pubSub);

	int status = 0;
	size_t eventIndex = 0;
	wEventType* event = pubsub_find_event_type(pubSub, EventName, &eventIndex);
	if (event)
	{
		for (size_t index = 0; index < event->EventHandlerCount; index++)
		{
			const pEventHandler handler = event->EventHandlers[index];
			if (handler)
			{
				const pEventHandlerInvoker invoker = pubSub->invokers[eventIndex].invokers[index];
				if (invoker)
					invoker((const void*)&handler, context, e);
				else
					handler(context, e);
				status++;
			}
		}
	}
	if (pubSub->synchronized)
		PubSub_Unlock(pubSub);

	return status;
}

/**
 * Construction, Destruction
 */

wPubSub* PubSub_New(BOOL synchronized)
{
	wPubSub* pubSub = (wPubSub*)calloc(1, sizeof(wPubSub));

	if (!pubSub)
		return nullptr;

	pubSub->synchronized = synchronized;

	if (pubSub->synchronized && !InitializeCriticalSectionAndSpinCount(&pubSub->lock, 4000))
		goto fail;

	pubSub->count = 0;
	pubSub->size = 64;

	pubSub->events = (wEventType*)calloc(pubSub->size, sizeof(wEventType));
	if (!pubSub->events)
		goto fail;

	pubSub->invokers = (wEventTypeInvokers*)calloc(pubSub->size, sizeof(wEventTypeInvokers));
	if (!pubSub->invokers)
		goto fail;

	return pubSub;
fail:
	WINPR_PRAGMA_DIAG_PUSH
	WINPR_PRAGMA_DIAG_IGNORED_MISMATCHED_DEALLOC
	PubSub_Free(pubSub);
	WINPR_PRAGMA_DIAG_POP
	return nullptr;
}

void PubSub_Free(wPubSub* pubSub)
{
	if (pubSub)
	{
		if (pubSub->synchronized)
			DeleteCriticalSection(&pubSub->lock);

		free(pubSub->invokers);
		free(pubSub->events);
		free(pubSub);
	}
}
