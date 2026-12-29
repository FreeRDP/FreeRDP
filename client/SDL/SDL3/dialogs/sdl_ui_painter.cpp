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

#include <algorithm>
#include <cmath>

#include "sdl_ui_painter.hpp"
#include "res/sdl3_resource_manager.hpp"

namespace sdl::ui
{
	namespace
	{
		enum SpriteKind
		{
			SPRITE_FILL,
			SPRITE_STROKE,
			SPRITE_SHADOW,
			SPRITE_ICON,
			SPRITE_SPINNER
		};

		/* Icons are a few strokes on a 24 x 24 grid. */
		enum class Shape
		{
			Line, /**< from a,b to c,d */
			Ring, /**< circle outline around a,b with radius c */
			Disc, /**< filled circle around a,b with radius c */
			Box,  /**< outline of the box at a,b sized c,d with corner radius e */
			Arc   /**< part of the circle around a,b with radius c, from d to e degrees */
		};

		struct Prim
		{
			Shape shape;
			float a;
			float b;
			float c;
			float d;
			float e;
		};

		constexpr float iconGrid = 24.0f;
		constexpr float iconStroke = 1.7f;
		constexpr float pi = 3.14159265358979f;

		struct FontSpec
		{
			float size;
			bool strong;
		};

		constexpr std::array<FontSpec, static_cast<size_t>(TextStyle::Count)> fontSpecs = { {
			{ 12.0f, false }, /* Caption */
			{ 14.0f, false }, /* Body */
			{ 14.0f, true },  /* BodyStrong */
			{ 16.0f, true },  /* Subtitle */
			{ 20.0f, true },  /* Title */
			{ 26.0f, true }   /* Display */
		} };

		const char* regularFont = "OpenSans-VariableFont_wdth,wght.ttf";
	} // namespace

	static const std::vector<Prim>& prims(Icon icon)
	{
		using S = Shape;
		static const std::vector<Prim> none;
		static const std::vector<Prim> monitor = { { S::Box, 2.5f, 3.5f, 19, 13, 2 },
			                                       { S::Line, 8, 20.5f, 16, 20.5f, 0 },
			                                       { S::Line, 12, 16.5f, 12, 20.5f, 0 } };
		static const std::vector<Prim> plus = { { S::Line, 12, 5, 12, 19, 0 },
			                                    { S::Line, 5, 12, 19, 12, 0 } };
		static const std::vector<Prim> close = { { S::Line, 6, 6, 18, 18, 0 },
			                                     { S::Line, 18, 6, 6, 18, 0 } };
		static const std::vector<Prim> check = { { S::Line, 4.5f, 12.5f, 9.5f, 17.5f, 0 },
			                                     { S::Line, 9.5f, 17.5f, 19.5f, 6.5f, 0 } };
		static const std::vector<Prim> chevronDown = { { S::Line, 6, 9, 12, 15, 0 },
			                                           { S::Line, 12, 15, 18, 9, 0 } };
		static const std::vector<Prim> chevronRight = { { S::Line, 9, 6, 15, 12, 0 },
			                                            { S::Line, 15, 12, 9, 18, 0 } };
		static const std::vector<Prim> arrowLeft = { { S::Line, 19, 12, 5, 12, 0 },
			                                         { S::Line, 11, 6, 5, 12, 0 },
			                                         { S::Line, 5, 12, 11, 18, 0 } };
		static const std::vector<Prim> arrowRight = { { S::Line, 5, 12, 19, 12, 0 },
			                                          { S::Line, 13, 6, 19, 12, 0 },
			                                          { S::Line, 19, 12, 13, 18, 0 } };
		static const std::vector<Prim> search = { { S::Ring, 10.5f, 10.5f, 6.5f, 0, 0 },
			                                      { S::Line, 15.3f, 15.3f, 20.5f, 20.5f, 0 } };
		static const std::vector<Prim> pencil = {
			{ S::Line, 16.5f, 3.5f, 20.5f, 7.5f, 0 }, { S::Line, 20.5f, 7.5f, 8.5f, 19.5f, 0 },
			{ S::Line, 8.5f, 19.5f, 3.5f, 20.5f, 0 }, { S::Line, 3.5f, 20.5f, 4.5f, 15.5f, 0 },
			{ S::Line, 4.5f, 15.5f, 16.5f, 3.5f, 0 }, { S::Line, 13.8f, 6.2f, 17.8f, 10.2f, 0 }
		};
		static const std::vector<Prim> trash = {
			{ S::Line, 4, 6.5f, 20, 6.5f, 0 },       { S::Line, 9, 6.5f, 9.5f, 3.5f, 0 },
			{ S::Line, 9.5f, 3.5f, 14.5f, 3.5f, 0 }, { S::Line, 14.5f, 3.5f, 15, 6.5f, 0 },
			{ S::Line, 6, 6.5f, 7, 20.5f, 0 },       { S::Line, 7, 20.5f, 17, 20.5f, 0 },
			{ S::Line, 17, 20.5f, 18, 6.5f, 0 },     { S::Line, 10, 10.5f, 10, 16.5f, 0 },
			{ S::Line, 14, 10.5f, 14, 16.5f, 0 }
		};
		static const std::vector<Prim> sliders = {
			{ S::Line, 3, 6, 6.6f, 6, 0 },    { S::Ring, 9, 6, 2.4f, 0, 0 },
			{ S::Line, 11.4f, 6, 21, 6, 0 },  { S::Line, 3, 12, 12.6f, 12, 0 },
			{ S::Ring, 15, 12, 2.4f, 0, 0 },  { S::Line, 17.4f, 12, 21, 12, 0 },
			{ S::Line, 3, 18, 5.6f, 18, 0 },  { S::Ring, 8, 18, 2.4f, 0, 0 },
			{ S::Line, 10.4f, 18, 21, 18, 0 }
		};
		static const std::vector<Prim> more = { { S::Disc, 5.5f, 12, 1.6f, 0, 0 },
			                                    { S::Disc, 12, 12, 1.6f, 0, 0 },
			                                    { S::Disc, 18.5f, 12, 1.6f, 0, 0 } };
		static const std::vector<Prim> folder = {
			{ S::Line, 3, 5.5f, 9.5f, 5.5f, 0 }, { S::Line, 9.5f, 5.5f, 12, 8.5f, 0 },
			{ S::Line, 12, 8.5f, 21, 8.5f, 0 },  { S::Line, 21, 8.5f, 21, 19.5f, 0 },
			{ S::Line, 21, 19.5f, 3, 19.5f, 0 }, { S::Line, 3, 19.5f, 3, 5.5f, 0 }
		};
		static const std::vector<Prim> eye = { { S::Arc, 12, 18, 10.5f, 215, 325 },
			                                   { S::Arc, 12, 6, 10.5f, 35, 145 },
			                                   { S::Ring, 12, 12, 2.8f, 0, 0 } };
		static const std::vector<Prim> eyeOff = { { S::Arc, 12, 18, 10.5f, 215, 325 },
			                                      { S::Arc, 12, 6, 10.5f, 35, 145 },
			                                      { S::Ring, 12, 12, 2.8f, 0, 0 },
			                                      { S::Line, 4.5f, 3.5f, 19.5f, 20.5f, 0 } };
		static const std::vector<Prim> lock = { { S::Box, 5, 10.5f, 14, 10, 2 },
			                                    { S::Arc, 12, 8, 4, 180, 360 },
			                                    { S::Line, 8, 8, 8, 10.5f, 0 },
			                                    { S::Line, 16, 8, 16, 10.5f, 0 } };
		static const std::vector<Prim> warning = { { S::Line, 12, 3.5f, 21.5f, 20, 0 },
			                                       { S::Line, 21.5f, 20, 2.5f, 20, 0 },
			                                       { S::Line, 2.5f, 20, 12, 3.5f, 0 },
			                                       { S::Line, 12, 9.5f, 12, 14, 0 },
			                                       { S::Disc, 12, 16.9f, 1.1f, 0, 0 } };
		static const std::vector<Prim> info = { { S::Ring, 12, 12, 9.5f, 0, 0 },
			                                    { S::Line, 12, 11, 12, 16.5f, 0 },
			                                    { S::Disc, 12, 7.7f, 1.1f, 0, 0 } };
		static const std::vector<Prim> error = { { S::Ring, 12, 12, 9.5f, 0, 0 },
			                                     { S::Line, 9, 9, 15, 15, 0 },
			                                     { S::Line, 15, 9, 9, 15, 0 } };
		static const std::vector<Prim> success = { { S::Ring, 12, 12, 9.5f, 0, 0 },
			                                       { S::Line, 7.8f, 12.4f, 10.8f, 15.4f, 0 },
			                                       { S::Line, 10.8f, 15.4f, 16.2f, 9, 0 } };
		static const std::vector<Prim> pin = {
			{ S::Line, 8, 3.5f, 16, 3.5f, 0 },       { S::Line, 9.5f, 3.5f, 9.5f, 10, 0 },
			{ S::Line, 14.5f, 3.5f, 14.5f, 10, 0 },  { S::Line, 9.5f, 10, 6.5f, 14.5f, 0 },
			{ S::Line, 14.5f, 10, 17.5f, 14.5f, 0 }, { S::Line, 6.5f, 14.5f, 17.5f, 14.5f, 0 },
			{ S::Line, 12, 14.5f, 12, 21, 0 }
		};
		static const std::vector<Prim> minimize = { { S::Line, 5.5f, 12, 18.5f, 12, 0 } };
		static const std::vector<Prim> fullscreen = {
			{ S::Line, 4, 9, 4, 4, 0 },     { S::Line, 4, 4, 9, 4, 0 },
			{ S::Line, 15, 4, 20, 4, 0 },   { S::Line, 20, 4, 20, 9, 0 },
			{ S::Line, 20, 15, 20, 20, 0 }, { S::Line, 20, 20, 15, 20, 0 },
			{ S::Line, 9, 20, 4, 20, 0 },   { S::Line, 4, 20, 4, 15, 0 }
		};
		static const std::vector<Prim> fullscreenExit = { { S::Box, 4, 8, 12, 12, 1.5f },
			                                              { S::Line, 8.5f, 8, 8.5f, 4, 0 },
			                                              { S::Line, 8.5f, 4, 20, 4, 0 },
			                                              { S::Line, 20, 4, 20, 15.5f, 0 },
			                                              { S::Line, 20, 15.5f, 16, 15.5f, 0 } };
		static const std::vector<Prim> user = { { S::Ring, 12, 8, 4, 0, 0 },
			                                    { S::Arc, 12, 20.5f, 7.5f, 180, 360 } };
		static const std::vector<Prim> key = { { S::Ring, 8, 15.5f, 4.5f, 0, 0 },
			                                   { S::Line, 11.3f, 12.2f, 20, 3.5f, 0 },
			                                   { S::Line, 16.5f, 7, 19, 9.5f, 0 },
			                                   { S::Line, 14, 9.5f, 15.8f, 11.3f, 0 } };
		static const std::vector<Prim> card = { { S::Box, 2.5f, 5, 19, 14, 2 },
			                                    { S::Box, 5.5f, 9, 5, 4.5f, 1 },
			                                    { S::Line, 13.5f, 10, 18, 10, 0 },
			                                    { S::Line, 13.5f, 13.5f, 18, 13.5f, 0 } };
		static const std::vector<Prim> copy = {
			{ S::Box, 8.5f, 8.5f, 12, 12, 2 },        { S::Line, 5.5f, 15.5f, 4.5f, 15.5f, 0 },
			{ S::Line, 3.5f, 14.5f, 3.5f, 4.5f, 0 },  { S::Line, 4.5f, 3.5f, 14.5f, 3.5f, 0 },
			{ S::Line, 15.5f, 4.5f, 15.5f, 5.5f, 0 }, { S::Arc, 4.5f, 14.5f, 1, 90, 180 },
			{ S::Arc, 4.5f, 4.5f, 1, 180, 270 },      { S::Arc, 14.5f, 4.5f, 1, 270, 360 }
		};

		switch (icon)
		{
			case Icon::Monitor:
				return monitor;
			case Icon::Plus:
				return plus;
			case Icon::Close:
				return close;
			case Icon::Check:
				return check;
			case Icon::ChevronDown:
				return chevronDown;
			case Icon::ChevronRight:
				return chevronRight;
			case Icon::ArrowLeft:
				return arrowLeft;
			case Icon::ArrowRight:
				return arrowRight;
			case Icon::Search:
				return search;
			case Icon::Pencil:
				return pencil;
			case Icon::Trash:
				return trash;
			case Icon::More:
				return more;
			case Icon::Sliders:
				return sliders;
			case Icon::Folder:
				return folder;
			case Icon::Eye:
				return eye;
			case Icon::EyeOff:
				return eyeOff;
			case Icon::Lock:
				return lock;
			case Icon::Warning:
				return warning;
			case Icon::Info:
				return info;
			case Icon::Error:
				return error;
			case Icon::Success:
				return success;
			case Icon::Pin:
				return pin;
			case Icon::Minimize:
				return minimize;
			case Icon::Fullscreen:
				return fullscreen;
			case Icon::FullscreenExit:
				return fullscreenExit;
			case Icon::User:
				return user;
			case Icon::Key:
				return key;
			case Icon::Card:
				return card;
			case Icon::Copy:
				return copy;
			default:
				return none;
		}
	}

	static float distSegment(float x, float y, float ax, float ay, float bx, float by)
	{
		const float dx = bx - ax;
		const float dy = by - ay;
		const float len2 = dx * dx + dy * dy;
		float t = 0.0f;
		if (len2 > 0.0f)
			t = std::clamp(((x - ax) * dx + (y - ay) * dy) / len2, 0.0f, 1.0f);
		return std::hypot(x - (ax + t * dx), y - (ay + t * dy));
	}

	/* signed distance to a box with rounded corners around the origin */
	static float distRoundBox(float x, float y, float halfW, float halfH, float radius)
	{
		const float qx = std::fabs(x) - (halfW - radius);
		const float qy = std::fabs(y) - (halfH - radius);
		const float outside = std::hypot(std::max(qx, 0.0f), std::max(qy, 0.0f));
		const float inside = std::min(std::max(qx, qy), 0.0f);
		return outside + inside - radius;
	}

	static float distArc(float x, float y, float cx, float cy, float radius, float from, float to)
	{
		const float deg = std::atan2(y - cy, x - cx) * 180.0f / pi;
		const float rel = std::fmod(deg - from + 720.0f, 360.0f);
		if (rel <= (to - from))
			return std::fabs(std::hypot(x - cx, y - cy) - radius);

		const float a0 = from * pi / 180.0f;
		const float a1 = to * pi / 180.0f;
		const float d0 =
		    std::hypot(x - (cx + radius * std::cos(a0)), y - (cy + radius * std::sin(a0)));
		const float d1 =
		    std::hypot(x - (cx + radius * std::cos(a1)), y - (cy + radius * std::sin(a1)));
		return std::min(d0, d1);
	}

	/* how much of a pixel a shape covers whose edge is dist pixels away, inside is < 0 */
	static float cover(float dist)
	{
		return std::clamp(0.5f - dist, 0.0f, 1.0f);
	}

	static float iconCoverage(const std::vector<Prim>& list, float unit, float x, float y)
	{
		/* x, y are pixels; the shapes are in grid units */
		const float gx = x / unit;
		const float gy = y / unit;
		const float half = std::max(iconStroke * unit / 2.0f, 0.6f);

		float best = 0.0f;
		for (const auto& p : list)
		{
			float c = 0.0f;
			switch (p.shape)
			{
				case Shape::Line:
					c = cover(distSegment(gx, gy, p.a, p.b, p.c, p.d) * unit - half);
					break;
				case Shape::Ring:
					c = cover(std::fabs(std::hypot(gx - p.a, gy - p.b) - p.c) * unit - half);
					break;
				case Shape::Disc:
					c = cover((std::hypot(gx - p.a, gy - p.b) - p.c) * unit);
					break;
				case Shape::Box:
				{
					const float d = distRoundBox(gx - (p.a + p.c / 2.0f), gy - (p.b + p.d / 2.0f),
					                             p.c / 2.0f, p.d / 2.0f, p.e);
					c = cover(std::fabs(d) * unit - half);
				}
				break;
				case Shape::Arc:
					c = cover(distArc(gx, gy, p.a, p.b, p.c, p.d, p.e) * unit - half);
					break;
				default:
					break;
			}
			best = std::max(best, c);
		}
		return best;
	}

	static TTF_Font* openFont(const char* name, float size)
	{
		auto ops = SDL3ResourceManager::get(SDLResourceManager::typeFonts(), name);
		if (!ops)
			return nullptr;
		return TTF_OpenFontIO(ops, true, size);
	}

	Painter::Painter(SDL_Renderer* renderer)
	    : _renderer(renderer), _engine(TTF_CreateRendererTextEngine(renderer))
	{
	}

	Painter::~Painter()
	{
		dropCaches();
		if (_engine)
			TTF_DestroyRendererTextEngine(_engine);
	}

	void Painter::dropCaches()
	{
		for (auto& entry : _sprites)
			SDL_DestroyTexture(entry.second.texture);
		_sprites.clear();
		for (auto& font : _fonts)
		{
			if (font)
				TTF_CloseFont(font);
			font = nullptr;
		}
	}

	void Painter::setScale(float scale)
	{
		const float s = (scale > 0.0f) ? scale : 1.0f;
		if (std::fabs(s - _scale) < 0.001f)
			return;
		_scale = s;
		dropCaches();
	}

	float Painter::scale() const
	{
		return _scale;
	}

	SDL_Renderer* Painter::renderer() const
	{
		return _renderer;
	}

	int Painter::px(float v) const
	{
		return static_cast<int>(std::lround(v * _scale));
	}

	SDL_FRect Painter::snap(const SDL_FRect& rect) const
	{
		const int x0 = px(rect.x);
		const int y0 = px(rect.y);
		const int x1 = px(rect.x + rect.w);
		const int y1 = px(rect.y + rect.h);
		return { static_cast<float>(x0), static_cast<float>(y0), static_cast<float>(x1 - x0),
			     static_cast<float>(y1 - y0) };
	}

	void Painter::clear(SDL_Color color)
	{
		SDL_SetRenderDrawBlendMode(_renderer, SDL_BLENDMODE_NONE);
		SDL_SetRenderDrawColor(_renderer, color.r, color.g, color.b, color.a);
		SDL_RenderClear(_renderer);
	}

	void Painter::fillRect(const SDL_FRect& rect, SDL_Color color)
	{
		const auto r = snap(rect);
		SDL_SetRenderDrawBlendMode(_renderer, SDL_BLENDMODE_BLEND);
		SDL_SetRenderDrawColor(_renderer, color.r, color.g, color.b, color.a);
		SDL_RenderFillRect(_renderer, &r);
	}

	SDL_Texture* Painter::rasterize(int width, int height, bool smooth,
	                                const std::function<float(float x, float y)>& coverage)
	{
		auto surface = SDL_CreateSurface(width, height, SDL_PIXELFORMAT_RGBA32);
		if (!surface)
			return nullptr;

		auto pixels = static_cast<Uint8*>(surface->pixels);
		for (int y = 0; y < height; y++)
		{
			Uint8* row = pixels + static_cast<size_t>(y) * static_cast<size_t>(surface->pitch);
			for (int x = 0; x < width; x++)
			{
				const float c =
				    coverage(static_cast<float>(x) + 0.5f, static_cast<float>(y) + 0.5f);
				row[0] = 0xff;
				row[1] = 0xff;
				row[2] = 0xff;
				row[3] = static_cast<Uint8>(std::lround(std::clamp(c, 0.0f, 1.0f) * 255.0f));
				row += 4;
			}
		}

		auto texture = SDL_CreateTextureFromSurface(_renderer, surface);
		SDL_DestroySurface(surface);
		if (!texture)
			return nullptr;
		SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND);
		SDL_SetTextureScaleMode(texture, smooth ? SDL_SCALEMODE_LINEAR : SDL_SCALEMODE_NEAREST);
		return texture;
	}

	const Painter::Sprite* Painter::sprite(const Key& key)
	{
		auto it = _sprites.find(key);
		if (it != _sprites.end())
			return &it->second;

		Sprite s;
		switch (key.at(0))
		{
			case SPRITE_FILL:
			{
				const auto radius = static_cast<float>(key.at(1));
				s.corner = key.at(1);
				s.size = 2 * s.corner + 2;
				const float half = static_cast<float>(s.size) / 2.0f;
				s.texture = rasterize(
				    s.size, s.size, false, [half, radius](float x, float y)
				    { return cover(distRoundBox(x - half, y - half, half, half, radius)); });
			}
			break;
			case SPRITE_STROKE:
			{
				const auto radius = static_cast<float>(key.at(1));
				const auto width = static_cast<float>(key.at(2));
				s.corner = std::max(key.at(1), key.at(2)) + 1;
				s.size = 2 * s.corner + 2;
				const float half = static_cast<float>(s.size) / 2.0f;
				s.texture =
				    rasterize(s.size, s.size, false,
				              [half, radius, width](float x, float y)
				              {
					              const float d =
					                  distRoundBox(x - half, y - half, half, half, radius);
					              return cover(d) * std::clamp(0.5f + d + width, 0.0f, 1.0f);
				              });
			}
			break;
			case SPRITE_SHADOW:
			{
				const auto radius = static_cast<float>(key.at(1));
				const auto blur = static_cast<float>(std::max(key.at(2), 1));
				s.corner = key.at(1) + 2 * key.at(2);
				s.size = 2 * s.corner + 2;
				const float half = static_cast<float>(s.size) / 2.0f;
				s.texture =
				    rasterize(s.size, s.size, false,
				              [half, radius, blur](float x, float y)
				              {
					              const float d = distRoundBox(x - half, y - half, half - blur,
					                                           half - blur, radius);
					              const float a = std::clamp(0.5f - d / (2.0f * blur), 0.0f, 1.0f);
					              return a * a * (3.0f - 2.0f * a);
				              });
			}
			break;
			case SPRITE_ICON:
			{
				const auto& list = prims(static_cast<Icon>(key.at(1)));
				s.size = key.at(2);
				const float unit = static_cast<float>(s.size) / iconGrid;
				s.texture = rasterize(s.size, s.size, false, [&list, unit](float x, float y)
				                      { return iconCoverage(list, unit, x, y); });
			}
			break;
			case SPRITE_SPINNER:
			{
				s.size = key.at(1);
				const auto thickness = static_cast<float>(key.at(2));
				const float half = static_cast<float>(s.size) / 2.0f;
				const float radius = half - thickness / 2.0f - 0.5f;
				s.texture =
				    rasterize(s.size, s.size, true,
				              [half, radius, thickness](float x, float y)
				              {
					              return cover(distArc(x, y, half, half, radius, 0.0f, 270.0f) -
					                           thickness / 2.0f);
				              });
			}
			break;
			default:
				break;
		}

		if (!s.texture)
			return nullptr;
		return &_sprites.emplace(key, s).first->second;
	}

	void Painter::drawSprite9(const Sprite& sprite, const SDL_FRect& dst, SDL_Color color)
	{
		const auto corner = static_cast<float>(sprite.corner);
		SDL_SetTextureColorMod(sprite.texture, color.r, color.g, color.b);
		SDL_SetTextureAlphaMod(sprite.texture, color.a);
		SDL_RenderTexture9Grid(_renderer, sprite.texture, nullptr, corner, corner, corner, corner,
		                       0.0f, &dst);
	}

	void Painter::fillRoundRect(const SDL_FRect& rect, float radius, SDL_Color color)
	{
		const auto r = snap(rect);
		if ((r.w <= 0.0f) || (r.h <= 0.0f))
			return;
		const int limit = static_cast<int>(std::min(r.w, r.h)) / 2;
		const int rad = std::min(px(radius), limit);
		if (rad <= 0)
		{
			fillRect(rect, color);
			return;
		}
		const auto s = sprite({ SPRITE_FILL, rad, 0, 0 });
		if (s)
			drawSprite9(*s, r, color);
	}

	void Painter::strokeRoundRect(const SDL_FRect& rect, float radius, float width, SDL_Color color)
	{
		const auto r = snap(rect);
		if ((r.w <= 0.0f) || (r.h <= 0.0f))
			return;
		const int limit = static_cast<int>(std::min(r.w, r.h)) / 2;
		const int rad = std::clamp(px(radius), 0, limit);
		const int w = std::clamp(px(width), 1, std::max(limit, 1));
		const auto s = sprite({ SPRITE_STROKE, rad, w, 0 });
		if (s)
			drawSprite9(*s, r, color);
	}

	void Painter::shadow(const SDL_FRect& rect, float radius, float blur, float offsetY,
	                     SDL_Color color)
	{
		auto r = snap(rect);
		const int b = std::max(px(blur), 1);
		const int rad = std::max(px(radius), 0);
		r.x -= static_cast<float>(b);
		r.y -= static_cast<float>(b) - static_cast<float>(px(offsetY));
		r.w += static_cast<float>(2 * b);
		r.h += static_cast<float>(2 * b);
		const auto s = sprite({ SPRITE_SHADOW, rad, b, 0 });
		if (s)
			drawSprite9(*s, r, color);
	}

	void Painter::icon(Icon icon, const SDL_FRect& rect, SDL_Color color)
	{
		if ((icon == Icon::None) || (icon >= Icon::Count))
			return;
		const int size = px(std::min(rect.w, rect.h));
		if (size <= 0)
			return;
		const auto s = sprite({ SPRITE_ICON, static_cast<int>(icon), size, 0 });
		if (!s)
			return;

		const auto r = snap(rect);
		const SDL_FRect dst = { r.x + std::floor((r.w - static_cast<float>(size)) / 2.0f),
			                    r.y + std::floor((r.h - static_cast<float>(size)) / 2.0f),
			                    static_cast<float>(size), static_cast<float>(size) };
		SDL_SetTextureColorMod(s->texture, color.r, color.g, color.b);
		SDL_SetTextureAlphaMod(s->texture, color.a);
		SDL_RenderTexture(_renderer, s->texture, nullptr, &dst);
	}

	void Painter::spinner(SDL_FPoint center, float radius, float thickness, float turns,
	                      SDL_Color color)
	{
		const int size = std::max(px(radius * 2.0f), 4);
		const int thick = std::max(px(thickness), 1);
		const auto s = sprite({ SPRITE_SPINNER, size, thick, 0 });
		if (!s)
			return;
		const SDL_FRect dst = { static_cast<float>(px(center.x)) - static_cast<float>(size) / 2.0f,
			                    static_cast<float>(px(center.y)) - static_cast<float>(size) / 2.0f,
			                    static_cast<float>(size), static_cast<float>(size) };
		SDL_SetTextureColorMod(s->texture, color.r, color.g, color.b);
		SDL_SetTextureAlphaMod(s->texture, color.a);
		SDL_RenderTextureRotated(_renderer, s->texture, nullptr, &dst,
		                         static_cast<double>(turns) * 360.0, nullptr, SDL_FLIP_NONE);
	}

	TTF_Font* Painter::font(TextStyle style)
	{
		const auto index = static_cast<size_t>(style);
		if (index >= _fonts.size())
			return nullptr;
		if (_fonts.at(index))
			return _fonts.at(index);

		const auto& spec = fontSpecs.at(index);
		const float size = std::max(std::round(spec.size * _scale), 6.0f);
		/* the font comes with one weight to SDL_ttf: the strong one is made from it */
		TTF_Font* font = openFont(regularFont, size);
		if (font && spec.strong)
			TTF_SetFontStyle(font, TTF_STYLE_BOLD);

		if (font)
			TTF_SetFontHinting(font, TTF_HINTING_LIGHT);
		_fonts.at(index) = font;
		return font;
	}

	float Painter::lineHeight(TextStyle style)
	{
		auto f = font(style);
		if (!f)
			return 0.0f;
		return static_cast<float>(TTF_GetFontHeight(f)) / _scale;
	}

	float Painter::textWidth(const std::string& text, TextStyle style)
	{
		auto f = font(style);
		if (!f || text.empty())
			return 0.0f;
		int w = 0;
		int h = 0;
		if (!TTF_GetStringSize(f, text.c_str(), text.size(), &w, &h))
			return 0.0f;
		return static_cast<float>(w) / _scale;
	}

	std::vector<std::string> Painter::wrap(const std::string& text, TextStyle style, float width)
	{
		std::vector<std::string> lines;
		size_t start = 0;
		while (start <= text.size())
		{
			const auto end = text.find('\n', start);
			auto rest = text.substr(start, (end == std::string::npos) ? end : end - start);
			std::replace(rest.begin(), rest.end(), '\t', ' ');
			while (!rest.empty() && (rest.back() == '\r'))
				rest.pop_back();

			if (rest.empty())
				lines.emplace_back();
			while (!rest.empty())
			{
				auto count = fit(rest, style, width);
				if (count >= rest.size())
				{
					lines.push_back(rest);
					break;
				}
				if (count == 0)
				{
					/* always take one character, or a narrow width never ends */
					count = 1;
					while ((count < rest.size()) &&
					       ((static_cast<unsigned char>(rest.at(count)) & 0xC0) == 0x80))
						count++;
				}
				auto cut = rest.rfind(' ', count);
				size_t next = 0;
				if ((cut == std::string::npos) || (cut == 0))
				{
					/* no space: after a separator reads better than inside a name or number */
					cut = count;
					const auto mark = rest.find_last_of(":/\\-,;.@_", count - 1);
					if ((mark != std::string::npos) && (mark > 0) && (mark + 1 < count))
						cut = mark + 1;
					next = cut;
				}
				else
					next = cut + 1;
				lines.push_back(rest.substr(0, cut));
				while ((next < rest.size()) && (rest.at(next) == ' '))
					next++;
				rest.erase(0, next);
			}

			if (end == std::string::npos)
				break;
			start = end + 1;
		}
		return lines;
	}

	SDL_FPoint Painter::wrappedSize(const std::string& text, TextStyle style, float wrapWidth)
	{
		if (text.empty())
			return { 0.0f, 0.0f };
		const auto lines = wrap(text, style, wrapWidth);
		float widest = 0.0f;
		for (const auto& line : lines)
			widest = std::max(widest, textWidth(line, style));
		return { widest, static_cast<float>(lines.size()) * lineHeight(style) };
	}

	size_t Painter::fit(const std::string& text, TextStyle style, float width)
	{
		auto f = font(style);
		if (!f || text.empty())
			return 0;
		int measured = 0;
		size_t length = 0;
		if (!TTF_MeasureString(f, text.c_str(), text.size(), std::max(px(width), 0), &measured,
		                       &length))
			return 0;
		return std::min(length, text.size());
	}

	std::string Painter::elide(const std::string& text, TextStyle style, float width)
	{
		if (textWidth(text, style) <= width)
			return text;

		static const std::string dots = "\xe2\x80\xa6";
		const float room = width - textWidth(dots, style);
		if (room <= 0.0f)
			return dots;
		auto length = fit(text, style, room);
		while ((length > 0) && (text.at(length - 1) == ' '))
			length--;
		return text.substr(0, length) + dots;
	}

	float Painter::text(const std::string& text, float x, float y, TextStyle style, SDL_Color color,
	                    float width, Align align)
	{
		auto f = font(style);
		if (!f || text.empty() || !_engine)
			return 0.0f;

		const std::string* str = &text;
		std::string shortened;
		float w = textWidth(text, style);
		if ((width > 0.0f) && (w > width))
		{
			shortened = elide(text, style, width);
			str = &shortened;
			w = textWidth(shortened, style);
		}

		float ox = x;
		if (width > 0.0f)
		{
			if (align == Align::Center)
				ox += (width - w) / 2.0f;
			else if (align == Align::End)
				ox += width - w;
		}

		auto t = TTF_CreateText(_engine, f, str->c_str(), str->size());
		if (!t)
			return 0.0f;
		TTF_SetTextColor(t, color.r, color.g, color.b, color.a);
		TTF_DrawRendererText(t, static_cast<float>(px(ox)), static_cast<float>(px(y)));
		TTF_DestroyText(t);
		return w;
	}

	float Painter::textInRect(const std::string& text, const SDL_FRect& rect, TextStyle style,
	                          SDL_Color color, Align align)
	{
		const float y = rect.y + (rect.h - lineHeight(style)) / 2.0f;
		return this->text(text, rect.x, y, style, color, rect.w, align);
	}

	float Painter::textWrapped(const std::string& text, const SDL_FRect& rect, TextStyle style,
	                           SDL_Color color)
	{
		if (text.empty())
			return 0.0f;
		const float step = lineHeight(style);
		float y = rect.y;
		for (const auto& line : wrap(text, style, rect.w))
		{
			if (!line.empty())
				this->text(line, rect.x, y, style, color);
			y += step;
		}
		return y - rect.y;
	}

	void Painter::applyClip()
	{
		if (_clips.empty())
			SDL_SetRenderClipRect(_renderer, nullptr);
		else
			SDL_SetRenderClipRect(_renderer, &_clips.back());
	}

	void Painter::pushClip(const SDL_FRect& rect)
	{
		const auto r = snap(rect);
		SDL_Rect clip = { static_cast<int>(r.x), static_cast<int>(r.y), static_cast<int>(r.w),
			              static_cast<int>(r.h) };
		if (!_clips.empty())
		{
			SDL_Rect both = {};
			if (!SDL_GetRectIntersection(&clip, &_clips.back(), &both))
				both = { clip.x, clip.y, 0, 0 };
			clip = both;
		}
		_clips.push_back(clip);
		applyClip();
	}

	void Painter::popClip()
	{
		if (!_clips.empty())
			_clips.pop_back();
		applyClip();
	}
} // namespace sdl::ui
