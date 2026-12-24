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

// What EncoderFirstPass needs of it. A test takes the place of a driver that refuses.
class MotionSearch {
public:
    MotionSearch() = default;
    virtual ~MotionSearch() = default;
    MotionSearch(const MotionSearch&) = delete;
    MotionSearch& operator=(const MotionSearch&) = delete;

    // For NV12 textures of that size on `device`, `atOnce` searches started and not finished at the most.
    virtual bool Open(ID3D11Device* device, int width, int height, size_t atOnce, std::string* error) = 0;
    virtual void Close() = 0;
    virtual bool Active() const = 0;
    // Starts a search and returns while it runs. Nothing may write to either texture until its Finish().
    virtual bool Start(ID3D11Texture2D* picture, ID3D11Texture2D* reference) = 0;
    // Waits for the oldest search. `costs`, which may be nullptr, gets NvencMotionSearch::Blocks(width) x
    // Blocks(height) values, row by row: what is left of a block after prediction, as a mean difference per pixel in
    // 8-bit steps.
    virtual bool Finish(std::vector<float>* costs) = 0;
    // NVENC's status of the last call that failed.
    virtual int LastError() const = 0;
};

class NvencMotionSearch final : public MotionSearch {
public:
    static constexpr int kBlock = 16;
    static constexpr int Blocks(int size) {
        return (size + kBlock - 1) / kBlock;
    }

    NvencMotionSearch();
    ~NvencMotionSearch() override;

    bool Open(ID3D11Device* device, int width, int height, size_t atOnce, std::string* error) override;
    void Close() override;
    bool Active() const override {
        return session_ != nullptr;
    }
    bool Start(ID3D11Texture2D* picture, ID3D11Texture2D* reference) override;
    bool Finish(std::vector<float>* costs) override;
    int LastError() const override {
        return lastError_;
    }

private:
    struct Session;
    bool Check(int status);

    std::unique_ptr<Session> session_;
    int lastError_ = 0;
};

}  // namespace ce::media
