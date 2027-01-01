/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * SDL Client UI toolkit: drawing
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

#pragma once

#include <array>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include <SDL3/SDL.h>
#include <SDL3_ttf/SDL_ttf.h>

namespace sdl::ui
{
	enum class Icon
	{
		None,
		Monitor,
		Plus,
		Close,
		Check,
		ChevronDown,
		ChevronRight,
		ArrowLeft,
		ArrowRight,
		Search,
		Pencil,
		Trash,
		More,
		Folder,
		Eye,
		EyeOff,
		Lock,
		Warning,
		Info,
		Error,
		Success,
		Pin,
		Minimize,
		Fullscreen,
		FullscreenExit,
		User,
		Key,
		Card,
		Copy,
		Sliders,
		Count
	};

	enum class TextStyle
	{
		Caption,    /**< 12, labels and hints */
		Body,       /**< 14, the default */
		BodyStrong, /**< 14 semibold, button labels and names */
		Subtitle,   /**< 16 semibold */
		Title,      /**< 20 semibold, dialog headings */
		Display,    /**< 26 semibold, page headings */
		Count
	};

	enum class Align
	{
		Start,
		Center,
		End
	};

	/** Draws with one renderer. Positions and sizes are device independent pixels and are
	 * multiplied with the scale, the result is snapped to whole pixels so edges stay sharp.
	 *
	 * Rounded shapes, shadows and icons are rasterized once per pixel size from their distance
	 * function into a white texture and tinted when drawn, so they are anti-aliased with every
	 * renderer, the software one included. */
	class Painter
	{
	  public:
		explicit Painter(SDL_Renderer* renderer);
		Painter(const Painter& other) = delete;
		Painter(Painter&& other) = delete;
		~Painter();
		Painter& operator=(const Painter& other) = delete;
		Painter& operator=(Painter&& other) = delete;

		/** Pixels per device independent pixel. Changing it drops everything cached. */
		void setScale(float scale);
		[[nodiscard]] float scale() const;
		[[nodiscard]] SDL_Renderer* renderer() const;

		void clear(SDL_Color color);
		void fillRect(const SDL_FRect& rect, SDL_Color color);
		void fillRoundRect(const SDL_FRect& rect, float radius, SDL_Color color);
		void strokeRoundRect(const SDL_FRect& rect, float radius, float width, SDL_Color color);
		/** A soft shadow under rect, blur wide and moved down by offsetY */
		void shadow(const SDL_FRect& rect, float radius, float blur, float offsetY,
		            SDL_Color color);
		/** The icon as a square in the middle of rect */
		void icon(Icon icon, const SDL_FRect& rect, SDL_Color color);
		/** An arc of three quarters of a circle, turned by turns full turns */
		void spinner(SDL_FPoint center, float radius, float thickness, float turns,
		             SDL_Color color);

		[[nodiscard]] float lineHeight(TextStyle style);
		[[nodiscard]] float textWidth(const std::string& text, TextStyle style);
		/** text as lines no wider than width: broken at its line breaks, then at spaces, and
		 * inside a word only when the word alone is too wide */
		[[nodiscard]] std::vector<std::string> wrap(const std::string& text, TextStyle style,
		                                            float width);
		/** The size of text broken into lines no wider than wrapWidth */
		[[nodiscard]] SDL_FPoint wrappedSize(const std::string& text, TextStyle style,
		                                     float wrapWidth);
		/** The bytes of text that fit into width, on a character boundary */
		[[nodiscard]] size_t fit(const std::string& text, TextStyle style, float width);
		/** text, shortened with an ellipsis when it is wider than width */
		[[nodiscard]] std::string elide(const std::string& text, TextStyle style, float width);

		/** One line with its top left at x, y. With a width the line is shortened to fit and
		 * aligned in it.
		 * @return the width drawn */
		float text(const std::string& text, float x, float y, TextStyle style, SDL_Color color,
		           float width = 0.0f, Align align = Align::Start);
		/** One line in the vertical middle of rect */
		float textInRect(const std::string& text, const SDL_FRect& rect, TextStyle style,
		                 SDL_Color color, Align align = Align::Start);
		/** Lines broken at rect's width, from its top.
		 * @return the height drawn */
		float textWrapped(const std::string& text, const SDL_FRect& rect, TextStyle style,
		                  SDL_Color color);

		/** Limit drawing to rect, inside the limits already set */
		void pushClip(const SDL_FRect& rect);
		void popClip();

	  private:
		struct Sprite
		{
			SDL_Texture* texture = nullptr;
			int size = 0;
			int corner = 0;
		};
		using Key = std::array<int, 4>;

		[[nodiscard]] int px(float v) const;
		[[nodiscard]] SDL_FRect snap(const SDL_FRect& rect) const;
		[[nodiscard]] TTF_Font* font(TextStyle style);
		[[nodiscard]] const Sprite* sprite(const Key& key);
		/** A white texture whose alpha is coverage(x, y) at the middle of every pixel */
		[[nodiscard]] SDL_Texture*
		rasterize(int width, int height, bool smooth,
		          const std::function<float(float x, float y)>& coverage);
		void drawSprite9(const Sprite& sprite, const SDL_FRect& dst, SDL_Color color);
		void dropCaches();
		void applyClip();

		SDL_Renderer* _renderer = nullptr;
		TTF_TextEngine* _engine = nullptr;
		float _scale = 1.0f;
		std::array<TTF_Font*, static_cast<size_t>(TextStyle::Count)> _fonts{};
		std::map<Key, Sprite> _sprites;
		std::vector<SDL_Rect> _clips;
	};
} // namespace sdl::ui
