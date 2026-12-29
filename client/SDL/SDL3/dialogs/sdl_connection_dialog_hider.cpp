#include "sdl_connection_dialog_hider.hpp"
#include "../sdl_context.hpp"

SDLConnectionDialogHider::SDLConnectionDialogHider(SdlContext* sdl) : _sdl(sdl)
{
	_sdl->getDialog().suspend();
}

SDLConnectionDialogHider::~SDLConnectionDialogHider()
{
	_sdl->getDialog().resume();
}
