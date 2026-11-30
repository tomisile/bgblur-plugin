// Matting.h - finds the person: runs the RVM model with Premiere's own ONNX Runtime (1.13).
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace Matting
{

// Load ONNX Runtime and the model if not done yet (thread-safe, done once per Premiere session).
// Returns false (and writes the reason to the log) if anything is missing.
bool EnsureLoaded();

// Run the model on one frame on its own (no memory of other frames).
//   rgb: planar float RGB, values 0..1, size 3 * w * h (all R, then all G, then all B).
//   downsampleRatio: RVM's internal scale for its main network (1.0 = none).
//   iterations: how many times to run on this frame, feeding back the model's memory (>= 1).
//   alpha: receives w * h values, 0 = background, 1 = person.
// Returns false on error (logged).
bool ComputeAlpha(const std::vector<float>& rgb, int w, int h, float downsampleRatio, int iterations, bool useGpu,
    std::vector<float>& alpha);

// True when the loaded model is the DirectML-ready version (tools\rvm_dml.py): it takes the frame already at
// RVM's internal size (~256 px short side, ratio ignored) and returns the mask at that size. Call after
// EnsureLoaded().
bool UsesSmallInput();

// One frame of a clip, for ComputeAlphaTemporal.
struct FrameRequest
{
    uint64_t clipId = 0;     // identifies the clip/effect instance (frames of different clips never share memory)
    long long frameIndex = 0; // frame number within the clip (consecutive frames differ by 1)
    const std::vector<float>* rgb = nullptr; // planar RGB 0..1 at w x h (the model input for this frame)
    int w = 0, h = 0;
    float downsampleRatio = 1.0f;
    bool draft = false;
    bool useGpu = true; // run on the Intel GPU (DirectML) when possible; falls back to the CPU automatically
    // Fetch an earlier frame of the same clip (framesBack >= 1) as planar RGB 0..1 at fw x fh.
    // Returns false if that frame is not available (e.g. before the start of the clip).
    std::function<bool(int framesBack, int fw, int fh, std::vector<float>& rgb)> fetchEarlier;
};

// Run the model on a frame using RVM's memory of the previous frames, for steady edges:
//   - the previous frame's memory is reused when it is cached (normal playback / export: one model run),
//   - a frame being computed by another render thread is waited for briefly,
//   - otherwise up to 3 earlier frames are fetched and run first at low resolution ("warm-up"),
//   - the same frame with an identical picture returns its cached matte without running the model at all.
bool ComputeAlphaTemporal(const FrameRequest& req, std::vector<float>& alpha);

// Announce early (before preparing the model input) that this thread will compute this frame, so that the
// thread rendering the next frame waits for it instead of redoing the work. Returns true if reserved.
// ComputeAlphaTemporal completes the reservation; CancelReservation drops it if the frame is abandoned
// (harmless after completion).
bool ReserveFrame(uint64_t clipId, int w, int h, long long frameIndex);
void CancelReservation(uint64_t clipId, int w, int h, long long frameIndex);

// Releases a reservation automatically when the render step ends for any reason (error or exception).
class FrameReservation
{
public:
    FrameReservation(uint64_t clipId, int w, int h, long long idx) : clip_(clipId), w_(w), h_(h), idx_(idx)
    {
        active_ = ReserveFrame(clipId, w, h, idx);
    }
    ~FrameReservation()
    {
        if (active_)
            CancelReservation(clip_, w_, h_, idx_);
    }
    FrameReservation(const FrameReservation&) = delete;
    FrameReservation& operator=(const FrameReservation&) = delete;

private:
    uint64_t clip_;
    int w_, h_;
    long long idx_;
    bool active_ = false;
};

} // namespace Matting
