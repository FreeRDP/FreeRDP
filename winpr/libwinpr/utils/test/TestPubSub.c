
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
	printf("MouseMotionEvent: x: %d y: %d\n", e->x, e->y);
}

static void MouseMotionEventHandler2(void* context, const MouseMotionEventArgs* e)
{
	int* count = (int*)context;
	if (count)
		(*count)++;
	printf("MouseMotionEvent2: x: %d y: %d\n", e->x, e->y);
}

static void GenericEventHandler(void* context, const wEventArgs* e)
{
	int* count = (int*)context;
	WINPR_UNUSED(e);
	if (count)
		(*count)++;
}

static void MouseButtonEventHandler(void* context, const MouseButtonEventArgs* e)
{
	printf("MouseButtonEvent: x: %d y: %d flags: %d button: %d\n", e->x, e->y, e->flags, e->button);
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

	PubSub_AddEventTypes(node, Node_Events, NODE_EVENT_COUNT);

	if (PubSub_SubscribeMouseMotion(node, MouseMotionEventHandler) < 0)
		return -1;
	if (PubSub_SubscribeMouseButton(node, MouseButtonEventHandler) < 0)
		return -1;

	/* Call Event Handler */
	{
		MouseMotionEventArgs e;

		e.x = 64;
		e.y = 128;

		if (PubSub_OnMouseMotion(node, nullptr, &e) < 0)
			return -1;
	}

	{
		MouseButtonEventArgs e;

		e.x = 23;
		e.y = 56;
		e.flags = 7;
		e.button = 1;

		if (PubSub_OnMouseButton(node, nullptr, &e) < 0)
			return -1;
	}

	{
		int count = 0;
		MouseMotionEventArgs e = WINPR_C_ARRAY_INIT;
		EventArgsInit(&e, "TestPubSub");
		e.x = 1;
		e.y = 2;

		if (PubSub_SubscribeMouseMotion(node, MouseMotionEventHandler2) < 0)
			return -1;
		if (PubSub_Subscribe(node, "MouseMotion", GenericEventHandler) < 0)
			return -1;

		if (PubSub_UnsubscribeMouseMotion(node, MouseMotionEventHandler) != 1)
			return -1;

		if (PubSub_OnEvent(node, "MouseMotion", &count, &e.e) != 2)
			return -1;
		if (count != 2)
			return -1;

		if (PubSub_Unsubscribe(node, "MouseMotion", GenericEventHandler) != 1)
			return -1;
		if (PubSub_UnsubscribeMouseMotion(node, MouseMotionEventHandler2) != 1)
			return -1;
		if (PubSub_UnsubscribeMouseButton(node, MouseButtonEventHandler) != 1)
			return -1;
		if (PubSub_OnMouseMotion(node, &count, &e) != 0)
			return -1;
	}

	PubSub_Free(node);

	return 0;
}
