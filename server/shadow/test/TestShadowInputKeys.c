#include <stdio.h>
#include <string.h>

#include <winpr/wtypes.h>
#include <winpr/synch.h>

#include <freerdp/input.h>

/* The input and ENCOMSP state machines are library-internal: compile them into the test. */
// NOLINTNEXTLINE(bugprone-suspicious-include)
#include "../shadow_input.c"
#undef TAG

/* The encoder is outside this input state-machine fixture. Redirect the reset
 * hook to a local stub: it is not exported by the Windows import library and a
 * fixture client has no encoder instance to reset. */
static int test_shadow_encoder_reset(rdpShadowEncoder* encoder)
{
	WINPR_UNUSED(encoder);
	return 1;
}

#define shadow_encoder_reset test_shadow_encoder_reset
// NOLINTNEXTLINE(bugprone-suspicious-include)
#include "../shadow_encomsp.c"
#undef shadow_encoder_reset

#define MAX_EVENTS 32

typedef struct
{
	UINT32 keyboardCalls;
	UINT16 keyboardFlags[MAX_EVENTS];
	UINT8 keyboardCode[MAX_EVENTS];
	UINT32 synchronizeCalls;
	UINT32 synchronizeFlags;
	UINT32 mouseCalls;
	UINT16 mouseFlags;
	UINT16 mouseX;
	UINT16 mouseY;
	UINT32 extendedCalls;
	UINT16 extendedFlags;
} INPUT_LOG;

static INPUT_LOG g_log;

static void log_reset(void)
{
	memset(&g_log, 0, sizeof(g_log));
}

static BOOL test_keyboard_event(rdpShadowSubsystem* subsystem, rdpShadowClient* client,
                                UINT16 flags, UINT8 code)
{
	WINPR_UNUSED(subsystem);
	WINPR_UNUSED(client);
	if (g_log.keyboardCalls >= MAX_EVENTS)
		return FALSE;
	g_log.keyboardFlags[g_log.keyboardCalls] = flags;
	g_log.keyboardCode[g_log.keyboardCalls] = code;
	g_log.keyboardCalls++;
	return TRUE;
}

static BOOL test_synchronize_event(rdpShadowSubsystem* subsystem, rdpShadowClient* client,
                                   UINT32 flags)
{
	WINPR_UNUSED(subsystem);
	WINPR_UNUSED(client);
	g_log.synchronizeCalls++;
	g_log.synchronizeFlags = flags;
	return TRUE;
}

static BOOL test_mouse_event(rdpShadowSubsystem* subsystem, rdpShadowClient* client, UINT16 flags,
                             UINT16 x, UINT16 y)
{
	WINPR_UNUSED(subsystem);
	WINPR_UNUSED(client);
	g_log.mouseCalls++;
	g_log.mouseFlags = flags;
	g_log.mouseX = x;
	g_log.mouseY = y;
	return TRUE;
}

static BOOL test_extended_mouse_event(rdpShadowSubsystem* subsystem, rdpShadowClient* client,
                                      UINT16 flags, UINT16 x, UINT16 y)
{
	WINPR_UNUSED(subsystem);
	WINPR_UNUSED(client);
	WINPR_UNUSED(x);
	WINPR_UNUSED(y);
	g_log.extendedCalls++;
	g_log.extendedFlags = flags;
	return TRUE;
}

typedef struct
{
	rdpShadowServer server;
	rdpShadowSubsystem subsystem;
	rdpShadowClient client1;
	rdpShadowClient client2;
	rdpInput input1;
	rdpInput input2;
	BOOL locked;
} INPUT_FIXTURE;

static void fixture_init_client(INPUT_FIXTURE* fixture, rdpShadowClient* client, rdpInput* input)
{
	client->server = &fixture->server;
	client->subsystem = &fixture->subsystem;
	client->mayView = TRUE;
	client->mayInteract = TRUE;
	input->context = &client->context;
	shadow_input_register_callbacks(input);
}

static BOOL fixture_init(INPUT_FIXTURE* fixture)
{
	memset(fixture, 0, sizeof(*fixture));
	if (!InitializeCriticalSectionAndSpinCount(&fixture->server.lock, 4000))
		return FALSE;
	fixture->locked = TRUE;
	fixture->server.subsystem = &fixture->subsystem;
	fixture->server.mayView = TRUE;
	fixture->server.mayInteract = TRUE;
	fixture->subsystem.KeyboardEvent = test_keyboard_event;
	fixture->subsystem.SynchronizeEvent = test_synchronize_event;
	fixture->subsystem.MouseEvent = test_mouse_event;
	fixture->subsystem.ExtendedMouseEvent = test_extended_mouse_event;
	fixture_init_client(fixture, &fixture->client1, &fixture->input1);
	fixture_init_client(fixture, &fixture->client2, &fixture->input2);
	log_reset();
	return TRUE;
}

static void fixture_uninit(INPUT_FIXTURE* fixture)
{
	if (fixture->locked)
		DeleteCriticalSection(&fixture->server.lock);
}

static size_t key_index(UINT16 flags, UINT8 code)
{
	size_t index = code;
	if (flags & KBD_FLAGS_EXTENDED)
		index |= 0x100;
	if (flags & KBD_FLAGS_EXTENDED1)
		index |= 0x200;
	return index;
}

static BOOL key_is_down(const rdpShadowClient* client, UINT16 flags, UINT8 code)
{
	const size_t index = key_index(flags, code);
	return (client->keysDown[index / 8] & (1u << (index % 8))) != 0;
}

static UINT16 keys_held(const INPUT_FIXTURE* fixture, UINT16 flags, UINT8 code)
{
	return fixture->server.keysHeld[key_index(flags, code)];
}

static BOOL press(rdpInput* input, UINT16 flags, UINT8 code)
{
	return input->KeyboardEvent(input, flags, code);
}

static BOOL release(rdpInput* input, UINT16 flags, UINT8 code)
{
	return input->KeyboardEvent(input, flags | KBD_FLAGS_RELEASE, code);
}

static BOOL test_key_counting(void)
{
	INPUT_FIXTURE fixture;
	if (!fixture_init(&fixture))
		return FALSE;

	BOOL ok = TRUE;
	const UINT8 code = 0x1E;

	/* Autorepeat is forwarded, but one logical client key is counted only once. */
	ok &= press(&fixture.input1, 0, code);
	ok &= press(&fixture.input1, KBD_FLAGS_DOWN, code);
	if (!ok || (keys_held(&fixture, 0, code) != 1) || !key_is_down(&fixture.client1, 0, code))
	{
		(void)fprintf(stderr, "repeated key down changed the shared key count\n");
		ok = FALSE;
	}

	ok &= release(&fixture.input1, 0, code);
	if (!ok || (keys_held(&fixture, 0, code) != 0) || key_is_down(&fixture.client1, 0, code))
	{
		(void)fprintf(stderr, "key release did not clear the shared key count\n");
		ok = FALSE;
	}

	/* The key is already up: focus synchronization must not invent another release. */
	log_reset();
	ok &= fixture.input1.SynchronizeEvent(&fixture.input1, 0);
	if (!ok || (g_log.keyboardCalls != 0))
	{
		(void)fprintf(stderr, "synchronize released a key the client no longer holds\n");
		ok = FALSE;
	}

	fixture_uninit(&fixture);
	return ok;
}

static BOOL test_shared_key_cleanup(void)
{
	INPUT_FIXTURE fixture;
	if (!fixture_init(&fixture))
		return FALSE;

	BOOL ok = TRUE;
	const UINT8 code = 0x1D;
	const UINT16 extended = KBD_FLAGS_EXTENDED;

	ok &= press(&fixture.input1, extended, code);
	ok &= press(&fixture.input2, extended, code);
	if (!ok || (keys_held(&fixture, extended, code) != 2))
	{
		(void)fprintf(stderr, "two clients do not share the extended key count\n");
		fixture_uninit(&fixture);
		return FALSE;
	}

	/* The first client synchronizes away: the second still holds the key, so no release is
	 * injected. */
	log_reset();
	ok &= fixture.input1.SynchronizeEvent(&fixture.input1, KBD_SYNC_CAPS_LOCK);
	if (!ok || (g_log.synchronizeCalls != 1) || (g_log.keyboardCalls != 0) ||
	    (keys_held(&fixture, extended, code) != 1) ||
	    key_is_down(&fixture.client1, extended, code) ||
	    !key_is_down(&fixture.client2, extended, code))
	{
		(void)fprintf(stderr, "synchronize released a key another client still holds\n");
		ok = FALSE;
	}

	/* The last holder synchronizing away injects exactly one extended-key release. */
	log_reset();
	ok &= fixture.input2.SynchronizeEvent(&fixture.input2, 0);
	if (!ok || (g_log.keyboardCalls != 1) ||
	    (g_log.keyboardFlags[0] != (KBD_FLAGS_RELEASE | extended)) ||
	    (g_log.keyboardCode[0] != code) || (keys_held(&fixture, extended, code) != 0) ||
	    key_is_down(&fixture.client2, extended, code))
	{
		(void)fprintf(stderr,
		              "last synchronize did not inject exactly one extended-key release "
		              "(calls=%" PRIu32 ", flags=0x%04" PRIx16 ")\n",
		              g_log.keyboardCalls, (g_log.keyboardCalls > 0) ? g_log.keyboardFlags[0] : 0);
		ok = FALSE;
	}

	fixture_uninit(&fixture);
	return ok;
}

static BOOL test_input_permissions_and_offsets(void)
{
	INPUT_FIXTURE fixture;
	if (!fixture_init(&fixture))
		return FALSE;

	BOOL ok = TRUE;
	fixture.server.shareSubRect = TRUE;
	fixture.server.subRect.left = 100;
	fixture.server.subRect.top = 50;
	fixture.subsystem.pointerX = 500;
	fixture.subsystem.pointerY = 500;

	ok &= fixture.input1.MouseEvent(&fixture.input1, PTR_FLAGS_MOVE, 7, 9);
	if (!ok || (g_log.mouseCalls != 1) || (g_log.mouseX != 107) || (g_log.mouseY != 59))
	{
		(void)fprintf(stderr, "mouse coordinates were not offset into the shared rectangle\n");
		ok = FALSE;
	}

	/* A viewer without interaction permission is dropped before the subsystem and leaves
	 * no key state behind. */
	fixture.client1.mayInteract = FALSE;
	log_reset();
	ok &= fixture.input1.MouseEvent(&fixture.input1, PTR_FLAGS_MOVE, 8, 10);
	ok &= press(&fixture.input1, 0, 0x20);
	if (!ok || (g_log.mouseCalls != 0) || (g_log.keyboardCalls != 0) ||
	    key_is_down(&fixture.client1, 0, 0x20) || (keys_held(&fixture, 0, 0x20) != 0))
	{
		(void)fprintf(stderr, "input from a client without interaction permission was used\n");
		ok = FALSE;
	}

	fixture_uninit(&fixture);
	return ok;
}

static BOOL test_control_revocation_releases_keys(void)
{
	INPUT_FIXTURE fixture;
	if (!fixture_init(&fixture))
		return FALSE;

	BOOL ok = TRUE;
	const UINT8 code = 0x1D;

	ok &= press(&fixture.input1, 0, code);
	if (!ok || (keys_held(&fixture, 0, code) != 1))
	{
		(void)fprintf(stderr, "key press was not tracked\n");
		fixture_uninit(&fixture);
		return FALSE;
	}

	/* Drop interaction but keep viewing: no keyboard event from the client is
	 * accepted afterwards, so the server must release what it injected. */
	log_reset();
	EncomspServerContext context = WINPR_C_ARRAY_INIT;
	context.custom = &fixture.client1;
	ENCOMSP_CHANGE_PARTICIPANT_CONTROL_LEVEL_PDU pdu = WINPR_C_ARRAY_INIT;
	pdu.Flags = ENCOMSP_REQUEST_VIEW;
	pdu.ParticipantId = 1;
	const UINT rc = encomsp_change_participant_control_level(&context, &pdu);
	if ((rc != CHANNEL_RC_OK) || fixture.client1.mayInteract || !fixture.client1.mayView ||
	    (g_log.keyboardCalls != 1) || (g_log.keyboardFlags[0] != KBD_FLAGS_RELEASE) ||
	    (g_log.keyboardCode[0] != code) || (keys_held(&fixture, 0, code) != 0) ||
	    key_is_down(&fixture.client1, 0, code))
	{
		(void)fprintf(stderr,
		              "control revocation did not release the held key "
		              "(rc=%" PRIu32 ", calls=%" PRIu32 ", held=%" PRIu16 ")\n",
		              rc, g_log.keyboardCalls, keys_held(&fixture, 0, code));
		ok = FALSE;
	}

	fixture_uninit(&fixture);
	return ok;
}

static BOOL test_control_request_is_capped_by_server_permissions(void)
{
	INPUT_FIXTURE fixture;
	if (!fixture_init(&fixture))
		return FALSE;

	fixture.server.mayInteract = FALSE;
	fixture.client1.mayInteract = FALSE;

	EncomspServerContext context = WINPR_C_ARRAY_INIT;
	context.custom = &fixture.client1;
	ENCOMSP_CHANGE_PARTICIPANT_CONTROL_LEVEL_PDU pdu = WINPR_C_ARRAY_INIT;
	pdu.Flags = ENCOMSP_REQUEST_INTERACT;
	pdu.ParticipantId = 1;
	const UINT rc = encomsp_change_participant_control_level(&context, &pdu);

	BOOL ok = TRUE;
	if ((rc != CHANNEL_RC_OK) || fixture.client1.mayInteract)
	{
		(void)fprintf(stderr, "interaction request escaped the server permission cap\n");
		ok = FALSE;
	}

	fixture_uninit(&fixture);
	return ok;
}

static BOOL test_shared_button_cleanup(void)
{
	INPUT_FIXTURE fixture;
	if (!fixture_init(&fixture))
		return FALSE;

	/* both clients hold the left button, the first one also an extended one */
	BOOL ok = TRUE;
	const UINT16 left = PTR_FLAGS_DOWN | PTR_FLAGS_BUTTON1;
	ok &= fixture.input1.MouseEvent(&fixture.input1, left, 7, 9);
	ok &= fixture.input2.MouseEvent(&fixture.input2, left, 20, 30);
	ok &= fixture.input1.ExtendedMouseEvent(&fixture.input1, PTR_XFLAGS_DOWN | PTR_XFLAGS_BUTTON1,
	                                        7, 9);

	/* the first leaves: only the button nobody else holds comes up */
	log_reset();
	ok &= shadow_input_release_buttons(&fixture.client1);
	if (!ok || (g_log.mouseCalls != 0) || (g_log.extendedCalls != 1) ||
	    (g_log.extendedFlags != PTR_XFLAGS_BUTTON1))
	{
		(void)fprintf(stderr, "a button another client holds was released, or an own one not\n");
		ok = FALSE;
	}

	/* the second leaves: one left button up, where its pointer was */
	log_reset();
	ok &= shadow_input_release_buttons(&fixture.client2);
	if (!ok || (g_log.mouseCalls != 1) || (g_log.mouseFlags != PTR_FLAGS_BUTTON1) ||
	    (g_log.mouseX != 20) || (g_log.mouseY != 30) || (g_log.extendedCalls != 0))
	{
		(void)fprintf(stderr, "the last holder's button was not released once\n");
		ok = FALSE;
	}

	/* a button that came up by itself is not released again */
	ok &= fixture.input1.MouseEvent(&fixture.input1, left, 7, 9);
	ok &= fixture.input1.MouseEvent(&fixture.input1, PTR_FLAGS_BUTTON1, 7, 9);
	log_reset();
	ok &= shadow_input_release_buttons(&fixture.client1);
	if (!ok || (g_log.mouseCalls != 0))
	{
		(void)fprintf(stderr, "a button that was up was released again\n");
		ok = FALSE;
	}

	/* one pressed by a relative event comes up too */
	ok &= fixture.input1.RelMouseEvent(&fixture.input1, left, 1, 1);
	log_reset();
	ok &= shadow_input_release_buttons(&fixture.client1);
	if (!ok || (g_log.mouseCalls != 1) || (g_log.mouseFlags != PTR_FLAGS_BUTTON1))
	{
		(void)fprintf(stderr, "a button pressed by a relative event was not released\n");
		ok = FALSE;
	}

	fixture_uninit(&fixture);
	return ok;
}

static BOOL test_control_revocation_releases_buttons(void)
{
	INPUT_FIXTURE fixture;
	if (!fixture_init(&fixture))
		return FALSE;

	BOOL ok = fixture.input1.MouseEvent(&fixture.input1, PTR_FLAGS_DOWN | PTR_FLAGS_BUTTON2, 7, 9);

	log_reset();
	EncomspServerContext context = WINPR_C_ARRAY_INIT;
	context.custom = &fixture.client1;
	ENCOMSP_CHANGE_PARTICIPANT_CONTROL_LEVEL_PDU pdu = WINPR_C_ARRAY_INIT;
	pdu.Flags = ENCOMSP_REQUEST_VIEW;
	pdu.ParticipantId = 1;
	const UINT rc = encomsp_change_participant_control_level(&context, &pdu);
	if (!ok || (rc != CHANNEL_RC_OK) || fixture.client1.mayInteract || (g_log.mouseCalls != 1) ||
	    (g_log.mouseFlags != PTR_FLAGS_BUTTON2))
	{
		(void)fprintf(stderr, "control revocation did not release the held button\n");
		ok = FALSE;
	}

	fixture_uninit(&fixture);
	return ok;
}

int TestShadowInputKeys(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	if (!test_key_counting())
		return -1;
	if (!test_shared_key_cleanup())
		return -1;
	if (!test_input_permissions_and_offsets())
		return -1;
	if (!test_control_revocation_releases_keys())
		return -1;
	if (!test_shared_button_cleanup())
		return -1;
	if (!test_control_revocation_releases_buttons())
		return -1;
	if (!test_control_request_is_capped_by_server_permissions())
		return -1;
	return 0;
}
