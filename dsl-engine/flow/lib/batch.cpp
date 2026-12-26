// Copyright 2026 Ralph Montague
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include <memoria/flow/batch.hpp>

#include <logos/writ/object_array.hpp>
#include <logos/writ/typed_array.hpp>

#include <cstring>

namespace memoria::flow {

namespace {

// An array of `n` elements whose values are the caller's to write.
template <typename T>
Expected<lw::TypedArray<T>*> array_of(lw::Arena& arena, size_t n)
{
    LOGOS_TRY(auto* a, lw::TypedArray<T>::create(arena, 0));
    LOGOS_TRY_VOID(a->extend_uninit(n, arena));
    return a;
}

}

Expected<Batch> Batch::make(size_t columns, size_t capacity, Fill fill)
{
    // The arrays' own headers, tags and padding are under 64 bytes each.
    const size_t bytes = 256 + columns * 80 + (columns + 1) * capacity * 8;
    LOGOS_TRY(auto doc, lw::WritCtr::make(bytes, lw::ArenaMode::GrowableSingleChunk));
    auto& arena = doc.arena();
    auto at = [&](const void* p) { return Word(static_cast<const uint8_t*>(p) - doc.blob_data()); };

    LOGOS_TRY(auto* head, array_of<Word>(arena, H_COLUMN + columns));
    if (at(head->data()) != HEADER_AT) {
        return make_error(ErrorCode::INTERNAL, "a batch's header is at {}, not at {}", at(head->data()), HEADER_AT);
    }
    LOGOS_TRY(auto* root, lw::ObjectArray::create(arena, columns + 2));
    auto add = [&](auto* a) {
        lw::AnyVal v;
        v.set_ref(a);
        return root->push_back(v, arena);
    };
    LOGOS_TRY_VOID(add(head));
    // An empty array has no bytes: its column is where the image ends.
    auto place = [&](auto* a) {
        if (fill == Fill::zeroed && capacity) {
            std::memset(a->data(), 0, capacity * 8);
        }
        return capacity ? at(a->data()) : Word(HEADER_AT);
    };
    Word* h = head->data();
    h[H_MAGIC] = BATCH_MAGIC;
    h[H_ROWS] = 0;
    h[H_CAPACITY] = capacity;
    h[H_COLUMNS] = columns;
    LOGOS_TRY(auto* w, array_of<int64_t>(arena, capacity));
    LOGOS_TRY_VOID(add(w));
    h[H_WEIGHTS] = place(w);
    for (size_t c = 0; c < columns; c++) {
        LOGOS_TRY(auto* a, array_of<Word>(arena, capacity));
        LOGOS_TRY_VOID(add(a));
        h[H_COLUMN + c] = place(a);
    }
    if (arena.chunk_count() != 1 || head->data() != h) {
        return make_error(ErrorCode::INTERNAL, "a batch of {} columns and {} rows outgrew its image", columns, capacity);
    }
    lw::AnyVal r;
    r.set_ref(root);
    doc.set_root(r);
    Batch b;
    b.doc_ = std::move(doc);
    b.head_ = h;
    return b;
}

Expected<BatchView> BatchView::open(std::span<const uint8_t> image)
{
    auto refuse = [&](std::string_view what) {
        return make_error(ErrorCode::CORRUPT_DATA, "not a batch ({} bytes): {}", image.size(), what);
    };
    if (reinterpret_cast<uintptr_t>(image.data()) % 8 != 0) {
        return refuse("its address is not a multiple of 8");
    }
    if (image.size() < HEADER_AT + H_COLUMN * 8) {
        return refuse("shorter than a header");
    }
    const Word* h = reinterpret_cast<const Word*>(image.data() + HEADER_AT);
    if (h[H_MAGIC] != BATCH_MAGIC) {
        return refuse("no magic, or another version");
    }
    if (h[H_COLUMNS] > (image.size() - HEADER_AT) / 8 - H_COLUMN) {
        return refuse("more columns than its header has room for");
    }
    if (h[H_CAPACITY] > image.size() / 8 || h[H_ROWS] > h[H_CAPACITY]) {
        return refuse("more rows than room");
    }
    const size_t bytes = h[H_CAPACITY] * 8;
    for (size_t c = 0; c <= h[H_COLUMNS]; c++) {
        const Word at = h[H_WEIGHTS + c];
        if (at % 8 != 0 || at < HEADER_AT || at > image.size() || bytes > image.size() - at) {
            return refuse(c ? "a column outside the image" : "the weights outside the image");
        }
    }
    return BatchView(h);
}

Expected<Frame> Frame::open(std::span<uint8_t> image)
{
    LOGOS_TRY_VOID(BatchView::open(image));
    return Frame(reinterpret_cast<Word*>(image.data() + HEADER_AT));
}

}
