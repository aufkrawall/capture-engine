#pragma once

// NVENC's motion search without an encode ("motion estimation only" mode).
//
// For each 16x16 block of a picture NVENC looks for the place in a reference
// picture it continues best and says what that leaves over. It belongs to
// NVENC's H.264 part on every GeForce since Maxwell and runs on NVENC's own
// engine alone: only the first search of a session takes a turn on the 3D
// engine, about 0.4 ms each for 960x540 on an RTX 5070. FFmpeg has no way to
// use it, so this talks to the driver itself.
//
// Open() and Close() where no other call runs, the rest from one thread.

#include <d3d11.h>

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

namespace ce::media {

class NvencMotionSearch {
public:
    static constexpr int kBlock = 16;
    static constexpr int Blocks(int size) {
        return (size + kBlock - 1) / kBlock;
    }

    NvencMotionSearch();
    ~NvencMotionSearch();
    NvencMotionSearch(const NvencMotionSearch&) = delete;
    NvencMotionSearch& operator=(const NvencMotionSearch&) = delete;

    // For NV12 textures of that size on `device`, `atOnce` searches started and not finished at the most.
    bool Open(ID3D11Device* device, int width, int height, size_t atOnce, std::string* error);
    void Close();
    bool Active() const {
        return session_ != nullptr;
    }

    // Starts a search and returns while it runs. Nothing may write to either texture until its Finish().
    bool Start(ID3D11Texture2D* picture, ID3D11Texture2D* reference);
    // Waits for the oldest search. `costs`, which may be nullptr, gets Blocks(width) x Blocks(height) values, row by
    // row: what is left of a block after prediction, as a mean difference per pixel in 8-bit steps.
    bool Finish(std::vector<float>* costs);
    // NVENC's status of the last call that failed.
    int LastError() const {
        return lastError_;
    }

private:
    struct Session;
    bool Check(int status);

    std::unique_ptr<Session> session_;
    int lastError_ = 0;
};

}  // namespace ce::media
