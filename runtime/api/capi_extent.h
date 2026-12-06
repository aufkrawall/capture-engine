// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The extent rule of the API structs that grow over time: a field is written only when the caller's struct_size covers
// all of it, and struct_size itself is never written. Shared by the status, setup and target entry points so one
// definition decides what a client built against an earlier API sees (include/cengine/cengine.h).

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace ce::capi {

// The offset of `field` within the struct it belongs to, as the caller's pointer sees it.
template <class S, class T>
size_t FieldOffset(const S* out, T S::*field) {
    const unsigned char* base = reinterpret_cast<const unsigned char*>(out);
    return static_cast<size_t>(reinterpret_cast<const unsigned char*>(&(out->*field)) - base);
}

// Stores `value` into `field` only when the caller's extent covers the whole field.
template <class S, class T, class V>
void StoreWithin(S* out, uint32_t extent, T S::*field, V value) {
    if (FieldOffset(out, field) + sizeof(T) <= extent)
        out->*field = static_cast<T>(value);
}

// Writes UTF-8 text into a fixed-size character field the caller's extent covers, as a terminated C string. Text
// longer than the field is cut back to a character boundary (a continuation byte, 10xxxxxx, never starts one), so the
// caller never receives a broken sequence. A view, so a fixed-size source buffer needs no std::string.
template <class S, size_t N>
void StoreTextWithin(S* out, uint32_t extent, char (S::*field)[N], std::string_view text) {
    if (FieldOffset(out, field) + N > extent)
        return;
    char* target = out->*field;
    std::memset(target, 0, N);
    size_t length = text.size() < N - 1 ? text.size() : N - 1;
    if (length < text.size()) {
        while (length > 0 && (static_cast<unsigned char>(text[length]) & 0xC0) == 0x80)
            --length;
    }
    if (length > 0)
        std::memcpy(target, text.data(), length);
}

}  // namespace ce::capi
