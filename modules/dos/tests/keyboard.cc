// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Kirill Zorin

#include "../input.h"

#include <cassert>

int main()
{
	dos::Input input;
	dos::Keyboard& keyboard{input.keyboard};
	auto&& send = [&](sapp_event_type type, sapp_keycode code, bool repeat = false)
	{
		sapp_event event{};
		event.type = type;
		event.key_code = code;
		event.key_repeat = repeat;
		input.handle(event);
	};
	auto&& expect = [&](sapp_keycode code, bool down)
	{
		const dos::Keyboard::Event* event{keyboard.dequeue()};
		assert(event && event->code == code && event->down == down);
	};

	assert(!keyboard.dequeue());
	send(SAPP_EVENTTYPE_KEY_DOWN, SAPP_KEYCODE_DOWN);
	send(SAPP_EVENTTYPE_KEY_UP, SAPP_KEYCODE_DOWN);
	send(SAPP_EVENTTYPE_KEY_DOWN, SAPP_KEYCODE_ENTER);
	send(SAPP_EVENTTYPE_KEY_DOWN, SAPP_KEYCODE_ENTER, true);
	assert(!keyboard.down(SAPP_KEYCODE_DOWN));
	assert(keyboard.down(SAPP_KEYCODE_ENTER));
	expect(SAPP_KEYCODE_DOWN, true);
	expect(SAPP_KEYCODE_DOWN, false);
	expect(SAPP_KEYCODE_ENTER, true);
	expect(SAPP_KEYCODE_ENTER, true);
	assert(!keyboard.dequeue());
	assert(keyboard.down(SAPP_KEYCODE_ENTER));

	send(SAPP_EVENTTYPE_KEY_DOWN, SAPP_KEYCODE_A);
	input.finish_frame();
	assert(!keyboard.dequeue());
	assert(keyboard.down(SAPP_KEYCODE_A));
	send(SAPP_EVENTTYPE_UNFOCUSED, SAPP_KEYCODE_INVALID);
	assert(!keyboard.down(SAPP_KEYCODE_A));
	assert(!keyboard.down(SAPP_KEYCODE_ENTER));
	expect(SAPP_KEYCODE_A, false);
	expect(SAPP_KEYCODE_ENTER, false);
	send(SAPP_EVENTTYPE_KEY_DOWN, SAPP_KEYCODE_INVALID);
	send(SAPP_EVENTTYPE_CHAR, SAPP_KEYCODE_A);
	assert(!keyboard.dequeue());

	auto&& mouse = [&](sapp_event_type type, sapp_mousebutton button)
	{
		sapp_event event{};
		event.type = type;
		event.mouse_button = button;
		input.handle(event);
	};
	auto&& expect_mouse = [&](sapp_mousebutton button, bool down)
	{
		const dos::MouseButtons::Event* event{input.mouse.dequeue()};
		assert(event && event->code == button && event->down == down);
	};

	mouse(SAPP_EVENTTYPE_MOUSE_DOWN, SAPP_MOUSEBUTTON_INVALID);
	mouse(SAPP_EVENTTYPE_MOUSE_DOWN, SAPP_MOUSEBUTTON_LEFT);
	mouse(SAPP_EVENTTYPE_MOUSE_DOWN, SAPP_MOUSEBUTTON_MIDDLE);
	mouse(SAPP_EVENTTYPE_MOUSE_UP, SAPP_MOUSEBUTTON_LEFT);
	assert(!input.mouse.down(SAPP_MOUSEBUTTON_LEFT));
	assert(input.mouse.down(SAPP_MOUSEBUTTON_MIDDLE));
	expect_mouse(SAPP_MOUSEBUTTON_LEFT, true);
	expect_mouse(SAPP_MOUSEBUTTON_MIDDLE, true);
	expect_mouse(SAPP_MOUSEBUTTON_LEFT, false);
	assert(!input.mouse.dequeue());

	mouse(SAPP_EVENTTYPE_MOUSE_DOWN, SAPP_MOUSEBUTTON_RIGHT);
	send(SAPP_EVENTTYPE_KEY_DOWN, SAPP_KEYCODE_A);
	input.finish_frame();
	assert(!input.mouse.dequeue());
	assert(input.mouse.down(SAPP_MOUSEBUTTON_RIGHT));
	send(SAPP_EVENTTYPE_UNFOCUSED, SAPP_KEYCODE_INVALID);
	expect(SAPP_KEYCODE_A, false);
	expect_mouse(SAPP_MOUSEBUTTON_RIGHT, false);
	expect_mouse(SAPP_MOUSEBUTTON_MIDDLE, false);
	assert(!input.mouse.down(SAPP_MOUSEBUTTON_RIGHT));
	assert(!input.mouse.down(SAPP_MOUSEBUTTON_MIDDLE));
	assert(!input.mouse.dequeue());
}
