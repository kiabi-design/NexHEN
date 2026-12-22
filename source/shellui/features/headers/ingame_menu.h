/*
Copyright (C) 2026 ItsJokerZz

This program is free software; you can redistribute it and/or modify it
under the terms of the GNU General Public License as published by the
Free Software Foundation; either version 3, or (at your option) any
later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; see the file COPYING. If not, see
<http://www.gnu.org/licenses/>.
*/

#pragma once

// Call once per frame from the ShellUI render thread. Reads the controller,
// checks the hotkey and draws the menu.
void ingame_menu_frame();

// Safe from any thread; the menu opens on the next frame.
void ingame_menu_request_open();

// Render thread only.
void ingame_menu_close();
bool ingame_menu_is_open();
