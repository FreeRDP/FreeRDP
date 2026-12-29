/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * SDL Client dialog gallery
 *
 * Copyright 2026 sphinxid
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

/* Shows one of the dialogs with sample content, to look at it without a server:
 *   TestSDLDialogGallery <input|pin|select|cert|changed|message|consent> [light|dark] */
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <SDL3/SDL.h>
#include <SDL3_ttf/SDL_ttf.h>

#include "../sdl_input_widget_pair_list.hpp"
#include "../sdl_message_dialog.hpp"
#include "../sdl_select_list.hpp"
#include "../sdl_ui_theme.hpp"

using sdl::ui::ButtonStyle;
using sdl::ui::DialogButton;
using sdl::ui::Icon;
using sdl::ui::setThemeMode;
using sdl::ui::themeModeFromString;
using sdl::ui::Tone;

static int input()
{
	std::vector<std::string> result;
	SdlInputWidgetPairList list("Credentials required for rdp.example.com",
	                            { "Username", "Domain", "Password" }, { "jdoe", "", "" },
	                            { 0, 0, SdlInputWidgetPairList::SDL_INPUT_MASK }, 1);
	list.describe(Icon::User, "Enter your credentials", "Credentials required for rdp.example.com",
	              "Continue");
	const int rc = list.run(result);
	for (const auto& r : result)
		printf("[%s]\n", r.c_str());
	return rc;
}

static int pin()
{
	std::vector<std::string> result;
	SdlInputWidgetPairList list(
	    "Credentials required for rdp.example.com", { "Device", "PIN" },
	    { "Yubico YubiKey OTP+FIDO+CCID 00 00", "" },
	    { SdlInputWidgetPairList::SDL_INPUT_READONLY, SdlInputWidgetPairList::SDL_INPUT_MASK });
	list.describe(Icon::Card, "Enter your smartcard PIN",
	              "Credentials required for rdp.example.com", "Continue");
	return list.run(result);
}

static int select()
{
	const std::vector<std::string> labels = {
		"jdoe-auth\n\tReader: Yubico YubiKey OTP+FIDO+CCID 00 00\n\tUser: jdoe@EXAMPLE\n\t"
		"Subject: CN=Jane Doe\n\tIssuer: CN=Example Issuing CA\n\tUPN: jdoe@example.com",
		"jdoe-admin\n\tReader: Yubico YubiKey OTP+FIDO+CCID 00 00\n\tUser: adm-jdoe@EXAMPLE\n\t"
		"Subject: CN=Jane Doe (admin)\n\tIssuer: CN=Example Issuing CA\n\tUPN: "
		"adm-jdoe@example.com",
		"legacy-card\n\tReader: Generic Smart Card Reader 01\n\tUser: f.legacy@OLD\n\t"
		"Subject: CN=Legacy\n\tIssuer: CN=Old CA\n\tUPN: f.legacy@old.example.com"
	};
	SdlSelectList list("Select a logon smartcard certificate", labels);
	return list.run();
}

static std::vector<DialogButton> certButtons()
{
	return { { 25, "Cancel", ButtonStyle::Secondary },
		     { 23, "Always trust", ButtonStyle::Secondary },
		     { 24, "Trust once", ButtonStyle::Primary } };
}

static int cert()
{
	const char* message =
	    "Common Name: WIN-R2D2C3PO.example.com\n"
	    "Subject:     CN = WIN-R2D2C3PO.example.com\n"
	    "Issuer:      CN = WIN-R2D2C3PO.example.com\n"
	    "Valid from:  Nov  3 08:12:44 2026 GMT\n"
	    "Valid to:    May  5 08:12:44 2027 GMT\n"
	    "Thumbprint:  "
	    "3f:9a:11:c4:7e:02:b8:55:d0:6c:1a:92:e7:48:0b:f3:26:8d:71:ae:59:04:cb:63:17:f0:8e:2d:a5:"
	    "7c:90:41\n"
	    "\n"
	    "The above X.509 certificate could not be verified, possibly because you do not have\n"
	    "the CA certificate in your certificate store, or the certificate has expired.\n"
	    "Please look at the OpenSSL documentation on how to add a private CA to the store.\n";
	SdlMessageDialog dialog("New certificate for rdp.example.com:3389 (RDP-Server)", message,
	                        Icon::Lock, Tone::Warning, certButtons(), 24, 25);
	return dialog.run();
}

static int changed()
{
	const char* message =
	    "New Certificate details:\n"
	    "Common Name: WIN-R2D2C3PO.example.com\n"
	    "Subject:     CN = WIN-R2D2C3PO.example.com\n"
	    "Issuer:      CN = WIN-R2D2C3PO.example.com\n"
	    "Thumbprint:  "
	    "3f:9a:11:c4:7e:02:b8:55:d0:6c:1a:92:e7:48:0b:f3:26:8d:71:ae:59:04:cb:63:17:f0:8e:2d:a5:"
	    "7c:90:41\n"
	    "\n"
	    "Old Certificate details:\n"
	    "Subject:     CN = WIN-R2D2C3PO.example.com\n"
	    "Issuer:      CN = WIN-R2D2C3PO.example.com\n"
	    "Thumbprint:  "
	    "a1:07:5c:e2:33:98:4f:d6:0b:7a:c9:15:62:8e:f4:20:bd:49:07:13:e8:5a:96:c1:3d:70:2f:84:"
	    "be:19:6d:05\n"
	    "\n"
	    "\n"
	    "The above X.509 certificate does not match the certificate used for previous "
	    "connections.\n"
	    "This may indicate that the certificate has been tampered with.\n"
	    "Please contact the administrator of the RDP server and clarify.\n";
	SdlMessageDialog dialog("Certificate for rdp.example.com:3389 (RDP-Server) has changed",
	                        message, Icon::Lock, Tone::Danger, certButtons(), 24, 25);
	return dialog.run();
}

static int message(bool consent)
{
	std::vector<DialogButton> buttons;
	if (consent)
		buttons.push_back({ 25, "Decline", ButtonStyle::Secondary });
	buttons.push_back({ 24, consent ? "Accept" : "OK", ButtonStyle::Primary });
	SdlMessageDialog dialog("[gateway]",
	                        "This computer system is for authorized use only. Activity on this "
	                        "system is monitored and recorded.\n\nBy continuing you agree to the "
	                        "acceptable use policy of Example Corp.",
	                        Icon::Info, Tone::Accent, buttons, 24, consent ? 25 : 24);
	return dialog.run();
}

int main(int argc, char* argv[])
{
	const char* what = (argc > 1) ? argv[1] : "input";
	if (argc > 2)
		setThemeMode(themeModeFromString(argv[2]));

	SDL_Init(SDL_INIT_VIDEO);
	TTF_Init();

	int rc = -1;
	if (strcmp(what, "input") == 0)
		rc = input();
	else if (strcmp(what, "pin") == 0)
		rc = pin();
	else if (strcmp(what, "select") == 0)
		rc = select();
	else if (strcmp(what, "cert") == 0)
		rc = cert();
	else if (strcmp(what, "changed") == 0)
		rc = changed();
	else if (strcmp(what, "message") == 0)
		rc = message(false);
	else if (strcmp(what, "consent") == 0)
		rc = message(true);
	printf("result %d\n", rc);

	TTF_Quit();
	SDL_Quit();
	return 0;
}
