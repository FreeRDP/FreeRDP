
#include <winpr/crt.h>
#include <winpr/thread.h>
#include <winpr/collections.h>

DEFINE_EVENT_BEGIN(MouseMotion)
int x;
int y;
DEFINE_EVENT_END(MouseMotion)

DEFINE_EVENT_BEGIN(MouseButton)
int x;
int y;
int flags;
int button;
DEFINE_EVENT_END(MouseButton)

static void MouseMotionEventHandler(void* context, const MouseMotionEventArgs* e)
{
	if (context)
		(*(int*)context) += 1;
	printf("MouseMotionEvent: x: %d y: %d\n", e->x, e->y);
}

static void MouseButtonEventHandler(void* context, const MouseButtonEventArgs* e)
{
	WINPR_UNUSED(context);
	printf("MouseButtonEvent: x: %d y: %d flags: %d button: %d\n", e->x, e->y, e->flags, e->button);
}

static void GenericEventHandler(void* context, const wEventArgs* e)
{
	WINPR_ASSERT(e);
	if (context)
		(*(int*)context) += 10;
}

static wEventType Node_Events[] = { DEFINE_EVENT_ENTRY(MouseMotion),
	                                DEFINE_EVENT_ENTRY(MouseButton) };

#define NODE_EVENT_COUNT (sizeof(Node_Events) / sizeof(wEventType))

int TestPubSub(int argc, char* argv[])
{
	wPubSub* node = nullptr;

	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	node = PubSub_New(TRUE);
	if (!node)
		return -1;

	int rc = -1;
	PubSub_AddEventTypes(node, Node_Events, NODE_EVENT_COUNT);

	if (PubSub_SubscribeMouseMotion(node, MouseMotionEventHandler) < 0)
		goto fail;
	if (PubSub_SubscribeMouseButton(node, MouseButtonEventHandler) < 0)
		goto fail;

	/* Call Event Handler */
	{
		MouseMotionEventArgs e = WINPR_C_ARRAY_INIT;

		EventArgsInit(&e, "TestPubSub");
		e.x = 64;
		e.y = 128;

		if (PubSub_OnMouseMotion(node, nullptr, &e) != 1)
			goto fail;

		/* Verify mixed generic + typed dispatch and invoker alignment across unsubscribes */
		int called = 0;
		if (PubSub_Subscribe(node, "MouseMotion", GenericEventHandler) < 0)
			goto fail;
		if ((PubSub_OnMouseMotion(node, &called, &e) != 2) || (called != 11))
			goto fail;

		if (PubSub_UnsubscribeMouseMotion(node, MouseMotionEventHandler) != 1)
			goto fail;
		if ((PubSub_OnMouseMotion(node, &called, &e) != 1) || (called != 21))
			goto fail;

		if (PubSub_SubscribeMouseMotion(node, MouseMotionEventHandler) < 0)
			goto fail;
		if (PubSub_Unsubscribe(node, "MouseMotion", GenericEventHandler) != 1)
			goto fail;
		if ((PubSub_OnMouseMotion(node, &called, &e) != 1) || (called != 22))
			goto fail;

		if (PubSub_SubscribeMouseMotion(node, MouseMotionEventHandler) < 0)
			goto fail;
		if (PubSub_UnsubscribeMouseMotion(node, MouseMotionEventHandler) != 1)
			goto fail;
		if (PubSub_OnMouseMotion(node, &called, &e) != 0)
			goto fail;
	}

	{
		MouseButtonEventArgs e = WINPR_C_ARRAY_INIT;

		EventArgsInit(&e, "TestPubSub");
		e.x = 23;
		e.y = 56;
		e.flags = 7;
		e.button = 1;

		if (PubSub_OnMouseButton(node, nullptr, &e) != 1)
			goto fail;
	}

	rc = 0;
fail:
	PubSub_Free(node);

	return rc;
}
