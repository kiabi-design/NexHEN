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

#include "i18n.h"
#include "config.h"
#include "system_includes.h"

#include <string_view>
#include <time.h>
#include <unordered_map>

namespace {

constexpr long long kRefreshMs = 500;
constexpr long long kPinnedMs = 2500;

std::atomic<unsigned> current_language{LANGUAGE_ENGLISH};
std::atomic<long long> valid_until{0};
std::atomic<i18n_provider_fn> provider{nullptr};

long long now_ms() {
  struct timespec now {};

  clock_gettime(CLOCK_MONOTONIC, &now);

  return (long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

unsigned valid_language(unsigned language) {
  return language < LANGUAGE_COUNT ? language : LANGUAGE_ENGLISH;
}

using dictionary = std::unordered_map<std::string_view, const char *>;

const dictionary &build(const i18n_entry *table, size_t count) {
  auto *map = new dictionary();

  map->reserve(count);

  for (size_t i = 0; i < count; ++i)
    map->emplace(table[i].english, table[i].text);

  return *map;
}

const dictionary &words() {
  static std::atomic<const dictionary *> cached;
  const dictionary *ready = cached.load(std::memory_order_acquire);

  if (ready)
    return *ready;

  const dictionary *built = &build(i18n_ru_table, i18n_ru_count);

  if (cached.compare_exchange_strong(ready, built, std::memory_order_acq_rel))
    return *built;

  delete built;

  return *ready;
}

const dictionary &plurals() {
  static std::atomic<const dictionary *> cached;
  const dictionary *ready = cached.load(std::memory_order_acquire);

  if (ready)
    return *ready;

  const dictionary *built = &build(i18n_ru_plurals, i18n_ru_plural_count);

  if (cached.compare_exchange_strong(ready, built, std::memory_order_acq_rel))
    return *built;

  delete built;

  return *ready;
}

} // namespace

void i18n_set_provider(i18n_provider_fn fn) {
  provider.store(fn, std::memory_order_release);
  valid_until.store(0, std::memory_order_release);
}

void i18n_set_language(unsigned language) {
  current_language.store(valid_language(language), std::memory_order_release);
  valid_until.store(now_ms() + kPinnedMs, std::memory_order_release);
}

unsigned i18n_language() {
  const long long now = now_ms();

  if (now < valid_until.load(std::memory_order_acquire))
    return current_language.load(std::memory_order_acquire);

  i18n_provider_fn fn = provider.load(std::memory_order_acquire);
  const unsigned wanted = fn ? fn() : (unsigned)config_integer("language", 0);

  current_language.store(valid_language(wanted), std::memory_order_release);
  valid_until.store(now + kRefreshMs, std::memory_order_release);

  return current_language.load(std::memory_order_acquire);
}

const char *tr(const char *english) {
  if (!english)
    return "";

  switch (i18n_language()) {
  case LANGUAGE_RUSSIAN: {
    const dictionary &map = words();
    auto found = map.find(english);

    return found == map.end() ? english : found->second;
  }

  default:
    return english;
  }
}

std::string tr(const std::string &english) { return tr(english.c_str()); }

std::string trf(const char *english, ...) {
  const char *format = tr(english);
  char small[256];
  va_list args, again;

  va_start(args, english);
  va_copy(again, args);

  const int needed = vsnprintf(small, sizeof(small), format, args);

  va_end(args);

  if (needed < 0) {
    va_end(again);

    return english;
  }

  if ((size_t)needed < sizeof(small)) {
    va_end(again);

    return small;
  }

  std::string text((size_t)needed, '\0');

  vsnprintf(text.data(), text.size() + 1, format, again);
  va_end(again);

  return text;
}

std::string tr_count(size_t count, const char *one, const char *many) {
  if (i18n_language() != LANGUAGE_RUSSIAN)
    return count == 1 ? one : many;

  const dictionary &map = plurals();
  auto found = map.find(one);

  if (found == map.end())
    return count == 1 ? one : many;

  // "one|few|many": 1 пакет, 2 пакета, 5 пакетов
  const std::string_view forms(found->second);
  const size_t first = forms.find('|');
  const size_t second = first == std::string_view::npos
                            ? std::string_view::npos
                            : forms.find('|', first + 1);

  if (second == std::string_view::npos)
    return std::string(forms);

  const size_t last_two = count % 100, last = count % 10;
  size_t form = 2;

  if (last == 1 && last_two != 11)
    form = 0;
  else if (last >= 2 && last <= 4 && (last_two < 12 || last_two > 14))
    form = 1;

  if (form == 0)
    return std::string(forms.substr(0, first));

  if (form == 1)
    return std::string(forms.substr(first + 1, second - first - 1));

  return std::string(forms.substr(second + 1));
}
