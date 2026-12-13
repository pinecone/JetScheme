// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Kirill Zorin

#pragma once

#include "sokol/sokol_app.h"

#include <cstddef>
#include <vector>

namespace dos
{
	template <typename Code, size_t count>
	class Buttons
	{
	public:
		struct Event
		{
			Code code;
			bool down;
		};

		void push(Code code, bool down)
		{
			if (static_cast<size_t>(code) < count)
			{
				held_[code] = down;
				events_.push_back({code, down});
			}
		}

		void release_all()
		{
			for (size_t index{0}; index < count; ++index)
			{
				if (held_[index])
				{
					push(static_cast<Code>(index), false);
				}
			}
		}

		bool down(Code code) const { return held_[code]; }

		const Event* dequeue()
		{
			return next_ < events_.size() ? &events_[next_++] : nullptr;
		}

		void finish_frame()
		{
			events_.clear();
			next_ = 0;
		}

	private:
		bool held_[count]{};
		std::vector<Event> events_;
		size_t next_{};
	};

	using Keyboard = Buttons<sapp_keycode, SAPP_MAX_KEYCODES>;
	using MouseButtons = Buttons<sapp_mousebutton, SAPP_MOUSEBUTTON_MIDDLE + 1>;

	struct Input
	{
		Keyboard keyboard;
		MouseButtons mouse;
		double dx{};
		double dy{};

		void handle(const sapp_event& event)
		{
			switch (event.type)
			{
			case SAPP_EVENTTYPE_UNFOCUSED:
				keyboard.release_all();
				mouse.release_all();
				dx = 0.0;
				dy = 0.0;
				break;
			case SAPP_EVENTTYPE_MOUSE_MOVE:
				dx += event.mouse_dx;
				dy += event.mouse_dy;
				break;
			case SAPP_EVENTTYPE_MOUSE_DOWN:
			case SAPP_EVENTTYPE_MOUSE_UP:
				mouse.push(event.mouse_button, event.type == SAPP_EVENTTYPE_MOUSE_DOWN);
				break;
			case SAPP_EVENTTYPE_KEY_DOWN:
			case SAPP_EVENTTYPE_KEY_UP:
				if (event.key_code != SAPP_KEYCODE_INVALID)
				{
					keyboard.push(event.key_code, event.type == SAPP_EVENTTYPE_KEY_DOWN);
				}
				break;
			default:
				break;
			}
		}

		void finish_frame()
		{
			keyboard.finish_frame();
			mouse.finish_frame();
		}
	};
}
