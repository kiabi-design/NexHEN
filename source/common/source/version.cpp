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

#include "version.h"

#define PS4_VERSION "v1.00"
#define PS4_BUILD "902"

#define PS5_VERSION "v1.00"
#define PS5_BUILD "902"

#ifdef __ORBIS__

const char version_name[] = PS4_VERSION;
const char build_number[] = PS4_BUILD;

#endif

#ifdef __PROSPERO__

const char version_name[] = PS5_VERSION;
const char build_number[] = PS5_BUILD;

#endif
