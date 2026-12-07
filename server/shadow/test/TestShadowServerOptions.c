#include <stdio.h>
#include <string.h>

#include <winpr/wtypes.h>
#include <winpr/crt.h>
#include <winpr/cmdline.h>

#include <freerdp/server/shadow.h>

/* The subset of freerdp-shadow-cli's table exercised here. As in
 * TestShadowCodecOptions, the table belongs to the program: this tests the
 * parser's handling of these options, not the program's table itself. */
static COMMAND_LINE_ARGUMENT_A options[] = {
	{ "port", COMMAND_LINE_VALUE_REQUIRED, "<number>", nullptr, nullptr, -1, nullptr,
	  "Server port" },
	{ "ipc-socket", COMMAND_LINE_VALUE_REQUIRED, "<ipc-socket>", nullptr, nullptr, -1, nullptr,
	  "Server IPC socket" },
	{ "bind-address", COMMAND_LINE_VALUE_REQUIRED, "<bind-address>", nullptr, nullptr, -1, nullptr,
	  "An address to bind to" },
	{ "max-connections", COMMAND_LINE_VALUE_REQUIRED, "<number>", nullptr, nullptr, -1, nullptr,
	  "maximum connections allowed to server, 0 to deactivate" },
	{ "rect", COMMAND_LINE_VALUE_REQUIRED, "<x,y,w,h>", nullptr, nullptr, -1, nullptr,
	  "Select rectangle within monitor to share" },
	{ nullptr, 0, nullptr, nullptr, nullptr, -1, nullptr, nullptr }
};

static int parse(rdpShadowServer* server, const char* option1, const char* option2)
{
	char* argv[] = { "freerdp-shadow-cli", (char*)option1, (char*)option2, nullptr };
	const int argc = option2 ? 3 : 2;
	return shadow_server_parse_command_line(server, argc, argv, options);
}

static BOOL expect_port(const char* option, BOOL accepted, DWORD expected)
{
	rdpShadowServer* server = shadow_server_new();
	if (!server)
		return FALSE;

	const int status = parse(server, option, nullptr);
	const DWORD got = server->port;
	shadow_server_free(server);

	if (((status >= 0) != accepted) || (accepted && (got != expected)) ||
	    (!accepted && (got != 3389)))
	{
		(void)fprintf(stderr, "%s: status %d port %" PRIu32 ", expected %s port %" PRIu32 "\n",
		              option, status, (UINT32)got, accepted ? "accepted" : "rejected",
		              (UINT32)expected);
		return FALSE;
	}
	return TRUE;
}

static BOOL test_port(void)
{
	BOOL ok = TRUE;
	ok &= expect_port("/port:1", TRUE, 1);
	ok &= expect_port("/port:3389", TRUE, 3389);
	ok &= expect_port("/port:65535", TRUE, 65535);
	ok &= expect_port("/port:0", FALSE, 3389);
	ok &= expect_port("/port:65536", FALSE, 3389);
	ok &= expect_port("/port:-1", FALSE, 3389);
	ok &= expect_port("/port:3389junk", FALSE, 3389);
	return ok;
}

static BOOL expect_max_connections(const char* option, BOOL accepted, size_t expected)
{
	rdpShadowServer* server = shadow_server_new();
	if (!server)
		return FALSE;

	const int status = parse(server, option, nullptr);
	const size_t got = server->maxClientsConnected;
	shadow_server_free(server);

	if (((status >= 0) != accepted) || (accepted && (got != expected)) || (!accepted && (got != 0)))
	{
		(void)fprintf(stderr, "%s: status %d max connections %zu, expected %s %zu\n", option,
		              status, got, accepted ? "accepted" : "rejected", expected);
		return FALSE;
	}
	return TRUE;
}

static BOOL test_max_connections(void)
{
	BOOL ok = TRUE;
	ok &= expect_max_connections("/max-connections:0", TRUE, 0);
	ok &= expect_max_connections("/max-connections:8", TRUE, 8);
	ok &= expect_max_connections("/max-connections:4294967295", TRUE, UINT32_MAX);
	ok &= expect_max_connections("/max-connections:4294967296", FALSE, 0);
	ok &= expect_max_connections("/max-connections:8junk", FALSE, 0);
	return ok;
}

static BOOL expect_rect(const char* option, BOOL accepted, const RECTANGLE_16* expected)
{
	rdpShadowServer* server = shadow_server_new();
	if (!server)
		return FALSE;

	const int status = parse(server, option, nullptr);
	const BOOL enabled = server->shareSubRect;
	RECTANGLE_16 got = server->subRect;
	shadow_server_free(server);

	BOOL valid = ((status >= 0) == accepted) && (enabled == accepted);
	if (valid && accepted)
		valid = memcmp(&got, expected, sizeof(got)) == 0;
	if (!valid)
	{
		(void)fprintf(stderr,
		              "%s: status %d enabled %d rect %" PRIu16 ",%" PRIu16 "-%" PRIu16 ",%" PRIu16
		              "\n",
		              option, status, enabled, got.left, got.top, got.right, got.bottom);
		return FALSE;
	}
	return TRUE;
}

static BOOL test_rect(void)
{
	BOOL ok = TRUE;
	const RECTANGLE_16 rect = { 10, 20, 310, 220 };
	const RECTANGLE_16 largest = { 0, 0, UINT16_MAX, UINT16_MAX };

	ok &= expect_rect("/rect:10,20,300,200", TRUE, &rect);
	ok &= expect_rect("/rect:0,0,65535,65535", TRUE, &largest);
	ok &= expect_rect("/rect:0,0,0,10", FALSE, nullptr);
	ok &= expect_rect("/rect:0,0,10,0", FALSE, nullptr);
	ok &= expect_rect("/rect:-1,0,10,10", FALSE, nullptr);
	ok &= expect_rect("/rect:0,0,65536,1", FALSE, nullptr);
	ok &= expect_rect("/rect:10,20,300", FALSE, nullptr);
	ok &= expect_rect("/rect:10,20,300,200junk", FALSE, nullptr);
	return ok;
}

static BOOL expect_endpoint(const char* option1, const char* option2, BOOL accepted,
                            const char* expected)
{
	rdpShadowServer* server = shadow_server_new();
	if (!server)
		return FALSE;

	const int status = parse(server, option1, option2);
	char* got = server->ipcSocket ? _strdup(server->ipcSocket) : nullptr;
	shadow_server_free(server);

	BOOL valid = (status >= 0) == accepted;
	if (valid && accepted)
		valid = got && (strcmp(got, expected) == 0);
	if (!valid)
	{
		(void)fprintf(stderr, "%s %s: status %d ipc socket '%s', expected %s '%s'\n", option1,
		              option2 ? option2 : "", status, got ? got : "(null)",
		              accepted ? "accepted" : "rejected", expected ? expected : "(null)");
		free(got);
		return FALSE;
	}
	free(got);
	return TRUE;
}

static BOOL test_endpoint_options(void)
{
	BOOL ok = TRUE;
	ok &= expect_endpoint("/ipc-socket:shadow-test", nullptr, TRUE, "shadow-test");
	ok &= expect_endpoint("/bind-address:127.0.0.1", nullptr, TRUE, "bind-address,127.0.0.1");
	ok &= expect_endpoint("/ipc-socket:shadow-test", "/bind-address:127.0.0.1", FALSE, nullptr);
	ok &= expect_endpoint("/bind-address:127.0.0.1", "/ipc-socket:shadow-test", FALSE, nullptr);
	return ok;
}

int TestShadowServerOptions(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	if (!test_port())
		return -1;
	if (!test_max_connections())
		return -1;
	if (!test_rect())
		return -1;
	if (!test_endpoint_options())
		return -1;
	return 0;
}
