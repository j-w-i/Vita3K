// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along
// with this program; if not, write to the Free Software Foundation, Inc.,
// 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.

#pragma once

#include <mem/ptr.h>
#include <module/vargs.h>

#include <fmt/format.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>

struct CPUState;

namespace module {

// Formats a printf text with the argument sizes of the guest, where long, size_t and pointers have 32
// bits. Args gives the next argument with next<T>() and a string argument's characters with
// for_each_char(address, limit, function). Every character of the text goes to out, without a NUL.
// Returns the length of the text.
template <typename Args, typename Out>
int format_text(const char *format, Args &args, Out &&out) {
    int count = 0;
    const auto put = [&](char character) {
        out(character);
        count++;
    };
    const auto put_text = [&](std::string_view text) {
        for (const char character : text)
            put(character);
    };
    const auto put_repeated = [&](char character, int times) {
        for (; times > 0; times--)
            put(character);
    };

    while (*format) {
        if (*format != '%') {
            put(*format++);
            continue;
        }
        format++;

        bool zero_pad = false, left = false, plus = false, space = false, hash = false;
        for (;; format++) {
            if (*format == '0')
                zero_pad = true;
            else if (*format == '-')
                left = true;
            else if (*format == '+')
                plus = true;
            else if (*format == ' ')
                space = true;
            else if (*format == '#')
                hash = true;
            else
                break;
        }

        const auto read_number = [&] {
            int64_t number = 0;
            for (; *format >= '0' && *format <= '9'; format++)
                number = std::min<int64_t>(number * 10 + (*format - '0'), INT32_MAX);
            return static_cast<int>(number);
        };
        int width = 0;
        if (*format == '*') {
            width = args.template next<int32_t>();
            // A negative width pads on the right
            if (width < 0) {
                left = true;
                width = static_cast<int>(std::min<int64_t>(-static_cast<int64_t>(width), INT32_MAX));
            }
            format++;
        } else {
            width = read_number();
        }
        // Negative for no precision
        int precision = -1;
        if (*format == '.') {
            format++;
            if (*format == '*') {
                precision = args.template next<int32_t>();
                format++;
            } else {
                precision = read_number();
            }
        }

        // The bytes of an integer argument
        int size = 4;
        if (*format == 'h') {
            size = 2;
            if (*++format == 'h') {
                size = 1;
                format++;
            }
        } else if (*format == 'l') {
            if (*++format == 'l') {
                size = 8;
                format++;
            }
        } else if (*format == 'j') {
            size = 8;
            format++;
        } else if (*format == 'z' || *format == 't') {
            format++;
        }

        // Prints a number, the zeros of a zero padding go between its prefix and its digits
        const auto put_number = [&](std::string_view prefix, std::string_view digits, bool zeros) {
            const int padding = width - static_cast<int>(prefix.size() + digits.size());
            if (!left && !zeros)
                put_repeated(' ', padding);
            put_text(prefix);
            if (!left && zeros)
                put_repeated('0', padding);
            put_text(digits);
            if (left)
                put_repeated(' ', padding);
        };
        const auto put_integer = [&](uint64_t value, int base, bool upper, std::string_view prefix) {
            char buffer[24];
            const auto end = std::to_chars(std::begin(buffer), std::end(buffer), value, base).ptr;
            std::string digits(buffer, end);
            if (upper)
                std::ranges::transform(digits, digits.begin(), [](char digit) { return digit >= 'a' ? static_cast<char>(digit - 'a' + 'A') : digit; });
            if (precision == 0 && value == 0)
                digits.clear();
            // No text of a game has more digits than this
            constexpr int max_precision = 1024;
            if (static_cast<int>(digits.size()) < precision)
                digits.insert(0, std::min(precision, max_precision) - digits.size(), '0');
            if (hash && base == 8 && !digits.starts_with('0'))
                digits.insert(0, 1, '0');
            put_number(prefix, digits, zero_pad && precision < 0);
        };
        const auto sign_of = [&](bool negative) -> std::string_view {
            return negative ? "-" : plus ? "+"
                : space                  ? " "
                                         : "";
        };

        const char conversion = *format;
        // A text that ends in a conversion has nothing to print for it
        if (!conversion)
            break;
        format++;
        switch (conversion) {
        case 'd':
        case 'i': {
            int64_t value = size == 8 ? args.template next<int64_t>() : args.template next<int32_t>();
            if (size == 2)
                value = static_cast<int16_t>(value);
            else if (size == 1)
                value = static_cast<int8_t>(value);
            const uint64_t magnitude = value < 0 ? 0 - static_cast<uint64_t>(value) : static_cast<uint64_t>(value);
            put_integer(magnitude, 10, false, sign_of(value < 0));
            break;
        }
        case 'u':
        case 'x':
        case 'X':
        case 'o': {
            uint64_t value = size == 8 ? args.template next<uint64_t>() : args.template next<uint32_t>();
            if (size == 2)
                value = static_cast<uint16_t>(value);
            else if (size == 1)
                value = static_cast<uint8_t>(value);
            const bool hex = conversion == 'x' || conversion == 'X';
            const std::string_view prefix = hex && hash && value ? (conversion == 'X' ? "0X" : "0x") : "";
            put_integer(value, hex ? 16 : conversion == 'o' ? 8
                                                            : 10,
                conversion == 'X', prefix);
            break;
        }
        case 'p': {
            const uint32_t value = args.template next<uint32_t>();
            put_number("", fmt::format("{:08X}", value), false);
            break;
        }
        case 'f':
        case 'F':
        case 'e':
        case 'E':
        case 'g':
        case 'G': {
            const double value = args.template next<double>();
            // The host's printf would use the decimal point of the host's language
            constexpr int max_precision = 1100;
            const int digits = precision < 0 ? 6 : std::min(precision, max_precision);
            const double magnitude = std::fabs(value);
            const std::string text = fmt::format(fmt::runtime(fmt::format("{{:{}.{}{}}}", hash ? "#" : "", digits, conversion)), magnitude);
            put_number(sign_of(std::signbit(value)), text, zero_pad && std::isfinite(value));
            break;
        }
        case 'c': {
            const char character = static_cast<char>(args.template next<int32_t>());
            put_number("", { &character, 1 }, false);
            break;
        }
        case 's': {
            const Address address = args.template next<uint32_t>();
            if (!address) {
                // The Vita doesn't count this text
                const int before = count;
                put_number("", std::string_view("(null)").substr(0, precision < 0 ? std::string_view::npos : precision), false);
                count = before;
                break;
            }
            const uint32_t limit = precision < 0 ? UINT32_MAX : static_cast<uint32_t>(precision);
            int length = 0;
            // The length is only needed ahead of the text to pad on the left
            if (!left && width > 0) {
                args.for_each_char(address, limit, [&](char) { length++; });
                put_repeated(' ', width - length);
                length = width;
            }
            args.for_each_char(address, limit, [&](char character) {
                put(character);
                if (left)
                    length++;
            });
            if (left)
                put_repeated(' ', width - length);
            break;
        }
        default:
            // Also the second % of a %%
            put(conversion);
            break;
        }
    }
    return count;
}

// The arguments of a guest's variadic call or va_list
struct GuestFormatArgs {
    CPUState &cpu;
    MemState &mem;
    vargs &args;

    template <typename T>
    T next() {
        return args.next<T>(cpu, mem);
    }

    // Calls function with the characters before the NUL, at most limit. Unmapped memory ends the text.
    template <typename Function>
    void for_each_char(Address address, uint32_t limit, Function &&function) {
        constexpr uint32_t page_size = 0x1000;
        const char *text = nullptr;
        for (uint32_t i = 0; i < limit; i++, address++) {
            if (!text || address % page_size == 0) {
                if (!is_valid_addr(mem, address))
                    return;
                text = Ptr<const char>(address).get(mem);
            }
            const char character = *text++;
            if (!character)
                return;
            function(character);
        }
    }
};

// The snprintf of a guest's text. Always ends a buffer that has room with a NUL, and returns the
// length the whole text has.
inline int format_to_buffer(char *buffer, size_t size, const char *format, CPUState &cpu, MemState &mem, vargs &args) {
    GuestFormatArgs guest_args{ cpu, mem, args };
    size_t position = 0;
    const size_t last = buffer && size ? size - 1 : 0;
    const int length = format_text(format, guest_args, [&](char character) {
        if (position < last)
            buffer[position++] = character;
    });
    if (buffer && size)
        buffer[position] = '\0';
    return length;
}

} // namespace module
