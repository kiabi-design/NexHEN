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

#include <stddef.h>
#include <string>

// Interface languages. The number is what config.ini stores under `language`
// and what the toolbox list in Configuration > System writes.
#define LANGUAGE_ENGLISH 0u
#define LANGUAGE_RUSSIAN 1u
#define LANGUAGE_COUNT 2u

typedef unsigned (*i18n_provider_fn)(void);

// A process that cannot read config.ini itself (ShellUI) registers a provider
// that returns the saved language. Everything else reads config.ini.
void i18n_set_provider(i18n_provider_fn provider);

// Makes a language current at once, without waiting for the next config read.
void i18n_set_language(unsigned language);

// The current language, one of LANGUAGE_*.
unsigned i18n_language();

// Looks the English text up in the dictionary of the current language and
// hands it back unchanged when there is no entry. The returned pointer stays
// valid for the life of the process.
const char *tr(const char *english);
std::string tr(const std::string &english);

// printf with a translated format. The translation has to keep the same
// conversions in the same order as the English text.
std::string trf(const char *english, ...)
    __attribute__((format(printf, 1, 2)));

// The word for `count` things: `one` when it is 1, `many` otherwise. Russian
// has a third form, so the dictionary decides there.
std::string tr_count(size_t count, const char *one, const char *many);

// Dictionary of a language, defined next to its translations.
struct i18n_entry {
  const char *english;
  const char *text;
};

extern const i18n_entry i18n_ru_table[];
extern const size_t i18n_ru_count;
extern const i18n_entry i18n_ru_plurals[];
extern const size_t i18n_ru_plural_count;
