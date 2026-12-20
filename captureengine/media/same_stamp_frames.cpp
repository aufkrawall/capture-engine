#include "same_stamp_frames.h"

#include <algorithm>
#include <cinttypes>
#include <cstddef>
#include <cstdio>
#include <cstring>

namespace ce::wgc {
namespace {

// 0 for formats that screen capture does not deliver.
UINT BytesPerPixel(DXGI_FORMAT format) {
    switch (format) {
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
            return 8;
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
            return 4;
        default:
            return 0;
    }
}

}  // namespace

bool SameStampFrames::IsHole(int64_t gap) const {
    return usualGap_ > 0 && gap * 2 > usualGap_ * 3;
}

void SameStampFrames::CountArrival(bool pair, int64_t stampQpc) {
    if (pair) {
        ++stats_.pairs;
        if (!lastWasPair_ && IsHole(lastGap_)) {
            ++stats_.holesBefore;
        }
        return;
    }
    ++stats_.frames;
    if (lastStamp_ <= 0) {
        return;
    }
    const int64_t gap = stampQpc - lastStamp_;
    if (IsHole(gap)) {
        ++stats_.holes;
        if (lastWasPair_) {
            ++stats_.holesAfter;
        }
    }
    // A pause of the source must not stretch the usual time for long.
    usualGap_ = usualGap_ > 0 ? usualGap_ + (std::min(gap, usualGap_ * 4) - usualGap_) / 16 : gap;
    lastGap_ = gap;
}

void SameStampFrames::Observe(int64_t stampQpc, int64_t qpcFrequency, ID3D11Device* device,
                              ID3D11DeviceContext* context, ID3D11Texture2D* texture) {
    if (stampQpc <= 0 || stampQpc < lastStamp_) {
        return;
    }
    if (firstStamp_ <= 0) {
        firstStamp_ = stampQpc;
    }
    const bool pair = stampQpc == lastStamp_;
    const bool followsPair = !pair && lastWasPair_;
    CountArrival(pair, stampQpc);

    if (context && !waiting_.empty()) {
        ReadFinished(context);
    }
    const bool sampling =
        qpcFrequency > 0 && ((stampQpc - firstStamp_) / qpcFrequency) % kSampleEverySeconds == 0;
    size_t slot = kNone;
    if (device && context && texture && (sampling || (followsPair && lastPairCompared_ && lastSlot_ != kNone))) {
        slot = CopyRows(device, context, texture);
    }
    bool pairCompared = false;
    if (slot != kNone && lastSlot_ != kNone && (pair || (followsPair && lastPairCompared_))) {
        ++slots_[slot].users;
        ++slots_[lastSlot_].users;
        waiting_.push_back({lastSlot_, slot, followsPair});
        pairCompared = pair;
    }
    lastSlot_ = slot;
    lastStamp_ = stampQpc;
    lastWasPair_ = pair;
    lastPairCompared_ = pairCompared;
}

size_t SameStampFrames::CopyRows(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* texture) {
    D3D11_TEXTURE2D_DESC desc = {};
    texture->GetDesc(&desc);
    if (device != device_ || desc.Width != width_ || desc.Height != height_ || desc.Format != format_) {
        DropReadback();
        device_ = device;
        width_ = desc.Width;
        height_ = desc.Height;
        format_ = desc.Format;
    }
    if (BytesPerPixel(desc.Format) == 0 || desc.Height < kRows || desc.SampleDesc.Count != 1) {
        return kNone;
    }
    size_t index = 0;
    while (index < kSlots && (slots_[index].users != 0 || index == lastSlot_)) {
        ++index;
    }
    if (index == kSlots) {
        return kNone;  // the GPU is behind: look at a later pair instead of waiting
    }
    Slot& slot = slots_[index];
    if (!slot.rows) {
        D3D11_TEXTURE2D_DESC rows = {};
        rows.Width = desc.Width;
        rows.Height = kRows;
        rows.MipLevels = rows.ArraySize = rows.SampleDesc.Count = 1;
        rows.Format = desc.Format;
        rows.Usage = D3D11_USAGE_STAGING;
        rows.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(device->CreateTexture2D(&rows, nullptr, &slot.rows))) {
            return kNone;
        }
    }
    for (UINT row = 0; row < kRows; ++row) {
        const UINT y = (2 * row + 1) * desc.Height / (2 * kRows);
        const D3D11_BOX box = {0, y, 0, desc.Width, y + 1, 1};
        context->CopySubresourceRegion(slot.rows.Get(), 0, 0, row, 0, texture, 0, &box);
    }
    return index;
}

void SameStampFrames::ReadFinished(ID3D11DeviceContext* context) {
    size_t done = 0;
    for (; done < waiting_.size(); ++done) {
        const Comparison& comparison = waiting_[done];
        ID3D11Texture2D* first = slots_[comparison.first].rows.Get();
        ID3D11Texture2D* second = slots_[comparison.second].rows.Get();
        D3D11_MAPPED_SUBRESOURCE a = {};
        D3D11_MAPPED_SUBRESOURCE b = {};
        // The second copy was submitted last: once it can be read, so can the first.
        const HRESULT secondResult = context->Map(second, 0, D3D11_MAP_READ, mapFlags_, &b);
        if (secondResult == DXGI_ERROR_WAS_STILL_DRAWING) {
            break;
        }
        const HRESULT firstResult = SUCCEEDED(secondResult)
                                        ? context->Map(first, 0, D3D11_MAP_READ, mapFlags_, &a)
                                        : secondResult;
        if (firstResult == DXGI_ERROR_WAS_STILL_DRAWING) {
            context->Unmap(second, 0);
            break;
        }
        if (SUCCEEDED(firstResult)) {
            const size_t rowBytes = static_cast<size_t>(width_) * BytesPerPixel(format_);
            bool same = true;
            for (UINT row = 0; same && row < kRows; ++row) {
                same = std::memcmp(static_cast<const uint8_t*>(a.pData) + static_cast<size_t>(a.RowPitch) * row,
                                   static_cast<const uint8_t*>(b.pData) + static_cast<size_t>(b.RowPitch) * row,
                                   rowBytes) == 0;
            }
            context->Unmap(first, 0);
            if (!comparison.following) {
                ++stats_.compared;
                lastPairWasNew_ = !same;
                stats_.newPicture += same ? 0 : 1;
            } else if (lastPairWasNew_ && same) {
                ++stats_.shownNext;
            }
        } else if (!comparison.following) {
            lastPairWasNew_ = false;
        }
        if (SUCCEEDED(secondResult)) {
            context->Unmap(second, 0);
        }
        --slots_[comparison.first].users;
        --slots_[comparison.second].users;
    }
    waiting_.erase(waiting_.begin(), waiting_.begin() + static_cast<std::ptrdiff_t>(done));
}

void SameStampFrames::DropReadback() {
    waiting_.clear();
    slots_ = {};
    lastSlot_ = kNone;
    lastPairCompared_ = false;
    lastPairWasNew_ = false;
}

void SameStampFrames::Reset() {
    DropReadback();
    stats_ = {};
    firstStamp_ = lastStamp_ = lastGap_ = usualGap_ = 0;
    lastWasPair_ = false;
    device_ = nullptr;
    width_ = height_ = 0;
    format_ = DXGI_FORMAT_UNKNOWN;
}

std::string SameStampFrames::Describe() const {
    if (stats_.pairs == 0) {
        return {};
    }
    char text[320];
    std::snprintf(text, sizeof(text),
                  "pairs=%" PRIu64 " of %" PRIu64 " compared=%" PRIu64 " newPicture=%" PRIu64
                  " samePicture=%" PRIu64 " shownAgainNext=%" PRIu64 " holeBefore=%" PRIu64 " holeAfter=%" PRIu64
                  " allHoles=%" PRIu64 " (%u rows compared, 1 s of every %lld s)",
                  stats_.pairs, stats_.pairs + stats_.frames, stats_.compared, stats_.newPicture,
                  stats_.compared - stats_.newPicture, stats_.shownNext, stats_.holesBefore, stats_.holesAfter,
                  stats_.holes, kRows, static_cast<long long>(kSampleEverySeconds));
    return text;
}

}  // namespace ce::wgc
