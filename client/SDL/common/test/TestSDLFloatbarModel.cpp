#include <cstdio>
#include <tuple>

#include "../../SDL3/sdl_floatbar_model.hpp"

using sdl::floatbar::Action;
using sdl::floatbar::Button;
using sdl::floatbar::Cursor;
using sdl::floatbar::Model;
using sdl::floatbar::Options;
using sdl::floatbar::Position;

#define CHECK(cond)                                                  \
	do                                                               \
	{                                                                \
		if (!(cond))                                                 \
		{                                                            \
			(void)fprintf(stderr, "line %d: %s\n", __LINE__, #cond); \
			return __LINE__;                                         \
		}                                                            \
	} while (0)

/* /floatbar without arguments */
static constexpr uint32_t defaults = 0x17;
static constexpr uint32_t visibleUnlocked = 0x15;
static constexpr uint32_t hiddenUnlocked = 0x11;

/* a 1920 px wide parent: the bar of 576 px is centered at 672 */
static Model bar(uint32_t flags, bool fullscreen = true, bool windowButtons = true)
{
	Model m(Options::from(flags), windowButtons, fullscreen, 0);
	m.setParentWidth(1920);
	return m;
}

static float centerOf(const Model& m, Button b)
{
	const auto area = m.buttonArea(b);
	return m.bounds().x + area.x + (area.w / 2);
}

static int checkOptions()
{
	auto o = Options::from(defaults);
	CHECK(o.enabled && o.sticky && o.visible && o.inFullscreen && !o.inWindow);
	CHECK(o.position == Position::Center);

	o = Options::from(0x71);
	CHECK(o.enabled && !o.sticky && !o.visible && o.inFullscreen && o.inWindow);
	CHECK(o.position == Position::Left);
	CHECK(Options::from(0x81).position == Position::Right);
	CHECK(Options::from(0xC1).position == Position::Center);
	CHECK(!Options::from(0x16).enabled);
	return 0;
}

static int checkPlacement()
{
	auto m = bar(defaults);
	CHECK(m.bounds().x == 672);
	CHECK(m.bounds().y == 0);
	CHECK(m.bounds().w == 576);
	CHECK(m.bounds().h == 27);

	CHECK(bar(defaults | 0x40).bounds().x == 0);
	CHECK(bar(defaults | 0x80).bounds().x == 1920 - 576);

	Model scaled(Options::from(defaults), true, true, 0);
	scaled.setScale(2);
	scaled.setParentWidth(3840);
	CHECK(scaled.bounds().x == 1344);
	CHECK(scaled.bounds().w == 1152);
	CHECK(scaled.bounds().h == 54);

	m.setParentWidth(300);
	CHECK(m.bounds().x == 0);
	CHECK(m.bounds().w == 300);
	return 0;
}

static int checkActive()
{
	CHECK(bar(defaults, true).active());
	CHECK(!bar(defaults, false).active());
	CHECK(bar(0x37, false).active());
	CHECK(!bar(0x16, true).active());

	/* inactive: the pointer goes to the session */
	auto m = bar(defaults, false);
	CHECK(!m.press(960, 10).consumed);
	return 0;
}

static int checkButtons()
{
	auto m = bar(defaults);
	CHECK(m.buttons().size() == 4);
	CHECK(m.buttonArea(Button::Lock).x == 32);
	CHECK(m.buttonArea(Button::Close).x == 521);
	CHECK(m.buttonArea(Button::Restore).x == 497);
	CHECK(m.buttonArea(Button::Minimize).x == 473);
	CHECK(m.titleArea().x == 104);
	CHECK(m.titleArea().w == 576 - 208);

	CHECK(bar(defaults, true, false).buttons().size() == 2);
	return 0;
}

static int checkClicks()
{
	auto m = bar(defaults);
	const struct
	{
		Button button;
		Action action;
	} clicks[] = { { Button::Minimize, Action::Minimize },
		           { Button::Restore, Action::ToggleFullscreen },
		           { Button::Close, Action::Close } };
	for (const auto& c : clicks)
	{
		const float x = centerOf(m, c.button);
		CHECK(m.motion(x, 10, false, 0).consumed);
		CHECK(m.hovered() == c.button);
		CHECK(m.press(x, 10).consumed);
		CHECK(m.release(x, 10, 0).action == c.action);
	}

	/* released off the button it was pressed on: nothing */
	const float close = centerOf(m, Button::Close);
	CHECK(m.press(close, 10).consumed);
	const auto r = m.release(close - 100, 10, 0);
	CHECK(r.consumed && (r.action == Action::None));

	CHECK(m.locked());
	const float lock = centerOf(m, Button::Lock);
	CHECK(m.press(lock, 10).consumed);
	CHECK(m.release(lock, 10, 0).redraw);
	CHECK(!m.locked());

	/* outside the bar: the session's */
	CHECK(!m.press(100, 10).consumed);
	CHECK(!m.press(960, 40).consumed);
	return 0;
}

static int checkAutoHide()
{
	CHECK(!bar(defaults).nextTick(0));

	auto m = bar(visibleUnlocked);
	CHECK(m.bounds().y == 0);
	CHECK(m.nextTick(0) == 3000);
	CHECK(m.tick(3000));
	CHECK(m.nextTick(3000) == 10);
	CHECK(m.tick(3250));
	CHECK(m.bounds().y == -25);
	CHECK(!m.tick(3300));
	CHECK(!m.nextTick(3300));

	/* the 2 px left of it bring it back, and it stays while the pointer is on it */
	CHECK(!m.motion(960, 2, false, 4000).consumed);
	CHECK(m.motion(960, 1, false, 4000).consumed);
	CHECK(m.tick(4250));
	CHECK(m.bounds().y == 0);
	CHECK(!m.nextTick(4250));
	CHECK(!m.motion(960, 100, false, 5000).consumed);
	CHECK(m.nextTick(5000) == 3000);

	/* a lock keeps it */
	CHECK(m.motion(centerOf(m, Button::Lock), 10, false, 6000).consumed);
	CHECK(m.press(centerOf(m, Button::Lock), 10).consumed);
	CHECK(m.release(centerOf(m, Button::Lock), 10, 6000).consumed);
	std::ignore = m.leave(6000);
	CHECK(!m.nextTick(6000));

	/* not shown in this mode: nothing to wait for */
	CHECK(!bar(visibleUnlocked, false).nextTick(0));

	auto hidden = bar(hiddenUnlocked);
	CHECK(hidden.bounds().y == -25);
	CHECK(!hidden.nextTick(0));
	return 0;
}

static int checkDrag()
{
	auto m = bar(defaults);
	CHECK(m.press(972, 10).consumed);
	CHECK(m.motion(1072, 10, true, 0).consumed);
	CHECK(m.bounds().x == 772);
	CHECK(m.motion(3000, 10, true, 0).consumed);
	CHECK(m.bounds().x == 1920 - 576);
	CHECK(m.release(3000, 10, 0).consumed);

	/* pulled down twice its height: out of fullscreen */
	CHECK(m.press(1500, 10).consumed);
	CHECK(m.motion(1500, 10 + 54, true, 0).action == Action::None);
	CHECK(m.motion(1500, 10 + 55, true, 0).action == Action::ToggleFullscreen);
	/* a pull that did not move it sideways leaves it where /floatbar puts it */
	auto pulled = bar(defaults);
	CHECK(pulled.press(972, 10).consumed);
	CHECK(pulled.motion(972, 40, true, 0).consumed);
	CHECK(pulled.release(972, 40, 0).consumed);
	pulled.setParentWidth(1000);
	CHECK(pulled.bounds().x == (1000 - 576) / 2);

	auto windowed = bar(0x37, false);
	CHECK(windowed.press(972, 10).consumed);
	CHECK(windowed.motion(972, 500, true, 0).action == Action::None);

	m = bar(defaults);
	CHECK(m.motion(672 + 574, 10, false, 0).consumed);
	CHECK(m.cursor() == Cursor::ResizeHorizontal);
	CHECK(m.press(672 + 574, 10).consumed);
	CHECK(m.motion(672 + 674, 10, true, 0).consumed);
	CHECK(m.bounds().w == 676);
	CHECK(m.release(672 + 674, 10, 0).consumed);

	/* narrowed from the right below the minimum: it stays where it was */
	m = bar(defaults);
	CHECK(m.press(672 + 574, 10).consumed);
	CHECK(m.motion(672 + 374, 10, true, 0).consumed);
	CHECK(m.bounds().x == 672);
	CHECK(m.bounds().w == 468);
	CHECK(m.release(672 + 374, 10, 0).consumed);

	m = bar(defaults);
	CHECK(m.press(674, 10).consumed);
	CHECK(m.motion(1174, 10, true, 0).consumed);
	CHECK(m.bounds().w == 468);
	CHECK(m.bounds().x == 672 + 576 - 468);
	CHECK(m.release(1174, 10, 0).consumed);

	/* a moved bar keeps its place when the parent changes */
	m.setParentWidth(1000);
	CHECK(m.bounds().x == 1000 - 468);
	return 0;
}

static int checkPointer()
{
	auto m = bar(defaults);
	CHECK(m.cursor() == Cursor::Session);
	CHECK(m.motion(972, 10, false, 0).consumed);
	CHECK(m.cursor() == Cursor::Arrow);
	CHECK(m.hasPointer());
	CHECK(!m.motion(972, 100, false, 0).consumed);
	CHECK(m.cursor() == Cursor::Session);

	/* a drag of the session passes over the bar */
	CHECK(!m.motion(972, 10, true, 0).consumed);
	CHECK(!m.hasPointer());

	CHECK(m.motion(972, 10, false, 0).consumed);
	CHECK(m.press(972, 10).consumed);
	CHECK(m.release(972, 10, 0).consumed);
	CHECK(m.secondPress(972, 10).action == Action::ToggleFullscreen);
	CHECK(m.release(972, 10, 0).consumed);
	CHECK(m.secondPress(centerOf(m, Button::Close), 10).consumed);
	CHECK(m.release(centerOf(m, Button::Close), 10, 0).action == Action::Close);
	return 0;
}

static int checkLostEvents()
{
	/* a release that never came: the next plain motion neither drags nor toggles */
	auto m = bar(defaults);
	CHECK(m.press(972, 10).consumed);
	CHECK(m.motion(972, 80, false, 0).action == Action::None);
	CHECK(m.bounds().x == 672);
	CHECK(!m.hasPointer());

	/* a double click whose first click was the session's */
	CHECK(!m.press(960, 29).consumed);
	const auto r = m.secondPress(960, 25);
	CHECK(r.consumed && (r.action == Action::None));
	CHECK(m.release(960, 25, 0).consumed);

	/* a touch that was cancelled */
	CHECK(m.press(972, 10).consumed);
	std::ignore = m.cancel(0);
	CHECK(!m.hasPointer());
	return 0;
}

static int checkReleaseOutside()
{
	/* dragged off the bar in a window: released outside, it hides again */
	auto m = bar(0x35, false);
	CHECK(m.motion(972, 10, false, 0).consumed);
	CHECK(m.press(972, 10).consumed);
	CHECK(m.motion(972, 200, true, 0).action == Action::None);
	CHECK(m.release(972, 200, 0).consumed);
	CHECK(!m.hasPointer());
	CHECK(m.cursor() == Cursor::Session);
	CHECK(m.nextTick(0) == 3000);
	return 0;
}

static int checkNarrow()
{
	auto m = bar(defaults);
	m.setParentWidth(150);
	CHECK(m.buttonArea(Button::Minimize).w == 0);
	CHECK(m.buttonArea(Button::Restore).w > 0);
	CHECK(m.buttonArea(Button::Lock).w > 0);
	return 0;
}

int TestSDLFloatbarModel([[maybe_unused]] int argc, [[maybe_unused]] char* argv[])
{
	for (auto* check :
	     { checkOptions, checkPlacement, checkActive, checkButtons, checkClicks, checkAutoHide,
	       checkDrag, checkPointer, checkLostEvents, checkReleaseOutside, checkNarrow })
	{
		const int rc = check();
		if (rc != 0)
			return rc;
	}
	return 0;
}
