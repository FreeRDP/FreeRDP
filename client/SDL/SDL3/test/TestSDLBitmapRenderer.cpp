/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * SDL Client bitmap renderer tests
 *
 * Copyright 2026 FreeRDP contributors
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

#define SDL_MAIN_HANDLED
#include <SDL3/SDL_main.h>

#include "../sdl_context.hpp"
#include "../sdl_types.hpp"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <vector>

#include <winpr/error.h>

[[nodiscard]] static bool expect(bool value, const char* message)
{
	if (!value)
		(void)fprintf(stderr, "FAIL: %s\n", message);
	return value;
}

[[nodiscard]] static bool testFrames(rdpContext* context)
{
	SdlContext sdl(context);
	auto* service = context->bitmapRenderService;
	if (!expect(service != nullptr, "create the SDL bitmap render service"))
		return false;

	struct Frame
	{
		DWORD width;
		DWORD height;
		LONG stride;
	};
	const std::array<Frame, 3> frames{ { { 1, 1, 4 }, { 3, 2, 12 }, { 3, 2, 16 } } };
	const GUID bgra{};
	bool rc = true;
	for (const auto& frame : frames)
	{
		IWTSBitmapRenderer* mapped = nullptr;
		if (!expect(service->GetMappedRenderer(1, nullptr, &mapped) == S_OK,
		            "create a mapped bitmap renderer"))
			return false;
		const auto release = [](IWTSBitmapRenderer* renderer) { renderer->Release(); };
		const std::unique_ptr<IWTSBitmapRenderer, decltype(release)> renderer(mapped, release);
		const DWORD size = static_cast<DWORD>(frame.stride) * (frame.height - 1) + frame.width * 4;
		std::vector<BYTE> pixels(size, 0x7f);

		const auto hr =
		    renderer->Render(bgra, frame.width, frame.height, frame.stride, size, pixels.data());
		if (hr != S_OK)
			(void)fprintf(stderr, "FAIL: %lux%lu bitmap with stride %ld returned 0x%08lx\n",
			              static_cast<unsigned long>(frame.width),
			              static_cast<unsigned long>(frame.height), static_cast<long>(frame.stride),
			              static_cast<unsigned long>(static_cast<UINT32>(hr)));
		rc &= hr == S_OK;

		BITMAP_RENDERER_STATISTICS stats{};
		rc &= expect(renderer->GetRendererStatistics(&stats) == S_OK,
		             "read bitmap renderer statistics");
		rc &= expect((stats.dwFramesDelivered == 1) && (stats.dwFramesDropped == 0),
		             "the complete frame is delivered, not dropped");
		rc &= expect(renderer->Render(bgra, frame.width, frame.height, frame.stride, size - 1,
		                              pixels.data()) == E_INVALIDARG,
		             "a truncated source buffer remains invalid");
		rc &= expect(renderer->RemoveMapping() == S_OK, "remove the bitmap renderer mapping");
	}

	const auto id = sdl.rendererAdd(2, nullptr);
	const std::array<BYTE, 4> pixel{};
	rc &= expect(!sdl.rendererFrame(id, pixel.data(), 0, 1, 4),
	             "rendererFrame rejects zero width directly");
	rc &= expect(!sdl.rendererFrame(id, pixel.data(), 1, 0, 4),
	             "rendererFrame rejects zero height directly");
	rc &= expect(!sdl.rendererFrame(id, pixel.data(), 0, 0, 4),
	             "rendererFrame rejects empty dimensions directly");
	sdl.rendererRemove(id);
	return rc;
}

static void freeInstance(freerdp* instance)
{
	freerdp_context_free(instance);
	freerdp_free(instance);
}

int main()
{
	SDL_SetMainReady();
	if (!SDL_Init(SDL_INIT_EVENTS))
	{
		(void)fprintf(stderr, "FAIL: initialize SDL events: %s\n", SDL_GetError());
		return EXIT_FAILURE;
	}

	bool rc = false;
	{
		const std::unique_ptr<freerdp, decltype(&freeInstance)> instance(freerdp_new(),
		                                                                 freeInstance);
		if (instance)
		{
			instance->ContextSize = sizeof(sdl_rdp_context);
			if (freerdp_context_new(instance.get()))
				rc = testFrames(instance->context);
			else
				(void)fprintf(stderr, "FAIL: create the FreeRDP context\n");
		}
		else
			(void)fprintf(stderr, "FAIL: create the FreeRDP instance\n");
	}
	SDL_Quit();
	return rc ? EXIT_SUCCESS : EXIT_FAILURE;
}
