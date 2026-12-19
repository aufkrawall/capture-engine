#include "program_delay.h"

#include <algorithm>
#include <cmath>
#include <cstring>

extern "C" {
#include <libavutil/mem.h>
#include <libavutil/tx.h>
}

namespace ce::audio {
namespace {

constexpr double kCellsPerSecond = 10'000'000.0 / HeardSignal::kCellHns;

constexpr int64_t Cells(double seconds) {
    return static_cast<int64_t>(seconds * kCellsPerSecond);
}

// The comparison window: as long as there is something to compare, up to four seconds.
constexpr int64_t kMaxWindow = Cells(4.0);
constexpr int64_t kMinWindow = Cells(0.75);
constexpr int64_t kIntervalUnknown = Cells(0.25);
constexpr int64_t kEarlierWhenNeeded = Cells(0.15);  // what is left has to bring news, not the last answer again
constexpr int64_t kIntervalKnown = Cells(2.0);
constexpr int64_t kSearch = Cells(30.0);  // how long a program without its output is compared as often as at the start

// A stream can only be late: what it holds was rendered before it was handed out. The start phase and the half packet
// taken off every time stamp leave at most this much the other way. An output that plays the program's sound later,
// because another program passes it on, is no reference for it.
constexpr int64_t kEarliest = -Cells(0.015);
// How far from the expected delay to look, and how much further for every second without an answer: no clock of a
// working sound card is further off than this.
constexpr int64_t kReach = Cells(0.1);
constexpr double kDriftReach = 300e-6;

constexpr float kSilence = 1e-5f;        // -100 dBFS
constexpr float kMinScore = 0.05f;       // unrelated signals stay below 0.04
constexpr float kMinDistinction = 3.0f;  // times the best answer elsewhere, which rules out tones and loops
constexpr float kStrongScore = 0.25f;    // enough on its own for a first answer
constexpr float kStay = 1.5f;            // how much better another output has to fit to take over
constexpr int64_t kPeakHalfWidth = Cells(0.001);

constexpr double kSameHns = 5'000.0;    // answers this close confirm each other
constexpr double kFollowHns = 15'000.0;  // and this close to the known delay are the same delay, drifted
constexpr double kFollowDrift = 10e-6;   // further apart after a time without answers: the drift is only known so well
constexpr int kConfirmFirst = 2;
constexpr int kConfirmJump = 3;
// The delay is a straight line in time, since both clocks are steady. Windows' time stamps for an output are less so:
// they wander by about a millisecond within a minute. Every answer therefore counts as much as a least-squares line
// through the last answers, at most these, would let it: five minutes' worth.
constexpr int kMaxAnswers = 150;
constexpr int kFirstAnswers = 4;  // as if so many had already said what was assumed before the first

template <typename Visit>
void ForEachFrame(const AudioPacket& packet, Visit&& visit) {
    const size_t channels = static_cast<size_t>(packet.channels);
    const size_t width = static_cast<size_t>(packet.bitsPerSample) / 8;
    const size_t frames = packet.data.size() / (channels * width);
    const uint8_t* at = packet.data.data();
    for (size_t frame = 0; frame < frames; ++frame) {
        float sum = 0.0f;
        for (size_t channel = 0; channel < channels; ++channel, at += width) {
            if (packet.isFloat) {
                float value = 0.0f;
                std::memcpy(&value, at, sizeof(value));
                sum += std::isfinite(value) ? value : 0.0f;
            } else {
                // Little-endian integers of any width: the sign sits in the last byte.
                int32_t value = static_cast<int32_t>(static_cast<int8_t>(at[width - 1])) * (1 << 8) + at[width - 2];
                sum += static_cast<float>(value) / 32768.0f;
            }
        }
        visit(frame, sum / static_cast<float>(channels));
    }
}

}  // namespace

void HeardSignal::Clear() {
    begin_ = end_ = 0;
}

void HeardSignal::Add(const AudioPacket& packet) {
    const bool readable = packet.isFloat ? packet.bitsPerSample == 32
                                         : (packet.bitsPerSample == 16 || packet.bitsPerSample == 24 ||
                                            packet.bitsPerSample == 32);
    if (packet.recordType != AudioPacketRecordType::Data || packet.data.empty() || packet.qpcPosition == 0 ||
        packet.sampleRate <= 0 || packet.channels <= 0 || packet.channels > 32 || !readable) {
        return;
    }
    const int64_t startHns = static_cast<int64_t>(packet.qpcPosition);
    const size_t frames =
        packet.data.size() / (static_cast<size_t>(packet.channels) * static_cast<size_t>(packet.bitsPerSample) / 8);
    if (frames == 0) {
        return;
    }
    const double cellsPerFrame = kCellsPerSecond / packet.sampleRate;
    const int64_t firstCell = startHns / kCellHns;
    const double firstOffset = static_cast<double>(startHns % kCellHns) / kCellHns;
    const int64_t endCell = firstCell + static_cast<int64_t>(firstOffset + static_cast<double>(frames) * cellsPerFrame) + 1;
    constexpr int64_t capacity = static_cast<int64_t>(kCapacity);
    if (endCell - firstCell >= capacity) {
        return;
    }
    if (sums_.empty()) {
        sums_.resize(kCapacity);
        counts_.resize(kCapacity);
    }
    if (begin_ == end_ || firstCell >= end_ + capacity || endCell <= end_ - capacity) {
        begin_ = end_ = firstCell;  // nothing heard yet, or a clock that has nothing to do with the history
    }
    for (int64_t cell = end_; cell < endCell; ++cell) {
        const size_t slot = static_cast<size_t>(cell) & (kCapacity - 1);
        sums_[slot] = 0.0f;
        counts_[slot] = 0;
    }
    end_ = std::max(end_, endCell);
    begin_ = std::max(begin_, end_ - capacity);
    ForEachFrame(packet, [&](size_t frame, float value) {
        const int64_t cell = firstCell + static_cast<int64_t>(firstOffset + static_cast<double>(frame) * cellsPerFrame);
        if (cell >= begin_) {
            const size_t slot = static_cast<size_t>(cell) & (kCapacity - 1);
            sums_[slot] += value;
            ++counts_[slot];
        }
    });
}

void HeardSignal::Read(int64_t firstCell, size_t count, float* out) const {
    for (size_t index = 0; index < count; ++index) {
        const int64_t cell = firstCell + static_cast<int64_t>(index);
        const size_t slot = static_cast<size_t>(cell) & (kCapacity - 1);
        out[index] = cell >= begin_ && cell < end_ && counts_[slot] > 0
                         ? sums_[slot] / static_cast<float>(counts_[slot])
                         : 0.0f;
    }
}

bool HeardSignal::IsSilent(int64_t firstCell, size_t count) const {
    double energy = 0.0;
    for (size_t index = 0; index < count; ++index) {
        float value = 0.0f;
        Read(firstCell + static_cast<int64_t>(index), 1, &value);
        energy += static_cast<double>(value) * value;
    }
    return energy <= static_cast<double>(kSilence) * kSilence * static_cast<double>(count);
}

// Correlation by phase alone: every frequency counts the same, so the answer is a sharp peak instead of the broad hill
// that bass-heavy sound gives, and other sound in the output only lowers it.
struct ProgramDelay::Correlator {
    static constexpr int kLength = 1 << 16;
    static_assert(kLength > kMaxWindow);
    static constexpr int kBins = kLength / 2 + 1;

    AVTXContext* forward = nullptr;
    AVTXContext* inverse = nullptr;
    av_tx_fn forwardFn = nullptr;
    av_tx_fn inverseFn = nullptr;
    float* time = nullptr;
    AVComplexFloat* program = nullptr;
    AVComplexFloat* output = nullptr;
    bool ready = false;

    Correlator() {
        const float one = 1.0f;
        time = static_cast<float*>(av_malloc(sizeof(float) * (kLength + 2)));
        program = static_cast<AVComplexFloat*>(av_malloc(sizeof(AVComplexFloat) * kBins));
        output = static_cast<AVComplexFloat*>(av_malloc(sizeof(AVComplexFloat) * kBins));
        ready = time && program && output &&
                av_tx_init(&forward, &forwardFn, AV_TX_FLOAT_RDFT, 0, kLength, &one, 0) >= 0 &&
                av_tx_init(&inverse, &inverseFn, AV_TX_FLOAT_RDFT, 1, kLength, &one, 0) >= 0;
    }
    ~Correlator() {
        av_tx_uninit(&forward);
        av_tx_uninit(&inverse);
        av_free(time);
        av_free(program);
        av_free(output);
    }
    Correlator(const Correlator&) = delete;
    Correlator& operator=(const Correlator&) = delete;

    // Transforms `window` cells from `firstCell`, faded in and out. False when they are silent.
    bool Load(const HeardSignal& signal, int64_t firstCell, size_t window, AVComplexFloat* spectrum) {
        signal.Read(firstCell, window, time);
        double energy = 0.0;
        const double step = 2.0 * 3.14159265358979323846 / static_cast<double>(window);
        for (size_t index = 0; index < window; ++index) {
            energy += static_cast<double>(time[index]) * time[index];
            time[index] *= static_cast<float>(0.5 - 0.5 * std::cos(step * static_cast<double>(index)));
        }
        if (energy <= static_cast<double>(kSilence) * kSilence * static_cast<double>(window)) {
            return false;
        }
        std::fill(time + window, time + kLength + 2, 0.0f);
        forwardFn(forward, spectrum, time, sizeof(float));
        return true;
    }

    // How many cells the program is behind the output, between `lowest` and `highest`. False when that is not clear.
    bool Delay(int64_t lowest, int64_t highest, double* cells, float* score) {
        constexpr int kFirstBin = static_cast<int>(60.0 / kCellsPerSecond * kLength);
        constexpr int kLastBin = static_cast<int>(5500.0 / kCellsPerSecond * kLength);
        double magnitudes = 0.0;
        for (int bin = kFirstBin; bin < kLastBin; ++bin) {
            const AVComplexFloat p = program[bin];
            const AVComplexFloat o = output[bin];
            const float re = p.re * o.re + p.im * o.im;
            const float im = p.im * o.re - p.re * o.im;
            output[bin] = {re, im};
            magnitudes += std::hypot(re, im);
        }
        const float floor = static_cast<float>(0.01 * magnitudes / (kLastBin - kFirstBin));
        if (!(floor > 0.0f)) {
            return false;
        }
        for (int bin = 0; bin < kBins; ++bin) {
            if (bin < kFirstBin || bin >= kLastBin) {
                output[bin] = {0.0f, 0.0f};
                continue;
            }
            const float weight = 1.0f / (std::hypot(output[bin].re, output[bin].im) + floor);
            output[bin] = {output[bin].re * weight, output[bin].im * weight};
        }
        inverseFn(inverse, time, output, sizeof(AVComplexFloat));

        const auto at = [this](int64_t lag) { return time[static_cast<size_t>((lag + kLength) % kLength)]; };
        int64_t best = lowest;
        for (int64_t lag = lowest; lag <= highest; ++lag) {
            if (at(lag) > at(best)) {
                best = lag;
            }
        }
        float elsewhere = 0.0f;
        for (int64_t lag = lowest; lag <= highest; ++lag) {
            if (std::abs(lag - best) > kPeakHalfWidth) {
                elsewhere = std::max(elsewhere, at(lag));
            }
        }
        // Two bins per real cosine: identical signals give one.
        const float unit = 2.0f * static_cast<float>(kLastBin - kFirstBin);
        const float peak = at(best);
        *score = peak / unit;
        if (best == lowest || best == highest || *score < kMinScore || peak < kMinDistinction * elsewhere) {
            return false;
        }
        const float before = at(best - 1);
        const float after = at(best + 1);
        const float curve = before - 2.0f * peak + after;
        *cells = static_cast<double>(best) + (curve < 0.0f ? 0.5 * (before - after) / curve : 0.0);
        return true;
    }
};

ProgramDelay::ProgramDelay(double drift) : hnsPerCell_(drift * HeardSignal::kCellHns) {}
ProgramDelay::~ProgramDelay() = default;

void ProgramDelay::Observe(const AudioPacket& packet) {
    signal_.Add(packet);
}

double ProgramDelay::At(int64_t cell) const {
    return known_ ? hns_ + hnsPerCell_ * static_cast<double>(cell - measuredCell_) : 0.0;
}

int64_t ProgramDelay::Hns() const {
    return static_cast<int64_t>(std::llround(At(signal_.EndCell())));
}

double ProgramDelay::Drift() const {
    return hnsPerCell_ / HeardSignal::kCellHns;
}

// Every output over what it has in common with the program, [beginCell, endCell) at most: outputs deliver independently of
// each other, and the one that plays the program may well be the one that is behind.
ProgramDelay::Match ProgramDelay::Compare(const HeardOutputs& outputs, int64_t expected, int64_t beginCell,
                                          int64_t endCell) {
    Match best;
    const int64_t unseen = std::max<int64_t>(0, endCell - lastMatchCell_);
    const int64_t reach = std::min<int64_t>(kReach + static_cast<int64_t>(kDriftReach * static_cast<double>(unseen)),
                                            (Correlator::kLength - kMaxWindow) / 2);
    const int64_t lowest = std::max(-reach, kEarliest - expected);
    bool compared = false;
    bool beginning = false;  // an output is heard, but not for long enough yet
    int64_t loadedEnd = 0;
    int64_t loadedWindow = 0;
    bool loaded = false;
    float bestRank = 0.0f;
    for (const auto& [stream, output] : outputs.Streams()) {
        const int64_t end = std::min(endCell, output.EndCell());
        const int64_t window = std::min(kMaxWindow, end - std::max(beginCell, output.BeginCell()));
        int64_t& comparedTo = comparedTo_[stream];
        if (end <= comparedTo) {
            continue;  // nothing new since the last time: it has stopped
        }
        if (window < kMinWindow) {
            beginning = beginning || endCell - end < kMinWindow;
            continue;
        }
        if (!correlator_) {
            correlator_ = std::make_unique<Correlator>();
        }
        if (!correlator_->ready) {
            break;
        }
        comparedTo = end;
        compared = true;
        if (end != loadedEnd || window != loadedWindow) {
            loaded = correlator_->Load(signal_, end - window + expected, static_cast<size_t>(window), correlator_->program);
            loadedEnd = end;
            loadedWindow = window;
        }
        if (!loaded || !correlator_->Load(output, end - window, static_cast<size_t>(window), correlator_->output)) {
            continue;
        }
        // Two outputs can play the same sound; the program then stays with the one it was found on.
        const float preference = known_ && stream == stats_.stream ? kStay : 1.0f;
        double cells = 0.0;
        float score = 0.0f;
        if (correlator_->Delay(lowest, reach, &cells, &score) && score * preference > bestRank) {
            bestRank = score * preference;
            best = {true, (static_cast<double>(expected) + cells) * HeardSignal::kCellHns, score, stream, end, window};
        }
    }
    const int64_t own = std::min(kMinWindow, endCell - beginCell);
    if (!compared && (beginning || own < kMinWindow)) {
        return best;
    }
    const bool settled = best.valid ? known_ : aloneCells_ >= kSearch;
    const int64_t interval = settled ? kIntervalKnown : kIntervalUnknown;
    nextCell_ = endCell + interval;
    if (best.valid) {
        returned_ = returned_ || aloneCells_ > 0;
        aloneCells_ = 0;
    } else if (!signal_.IsSilent(endCell - own + expected, static_cast<size_t>(own))) {
        ++stats_.unmatched;
        aloneCells_ += interval;
    }
    return best;
}

bool ProgramDelay::Update(const HeardOutputs& outputs, bool now) {
    // The program's own end is taken off by the expected delay, since that much of the output's time is still to come
    // out of it.
    const int64_t expected = std::llround(At(signal_.EndCell()) / HeardSignal::kCellHns);
    const int64_t endCell = signal_.EndCell() - std::max<int64_t>(0, expected);
    if (endCell < nextCell_ - (now ? kEarlierWhenNeeded : 0)) {
        return false;
    }
    if (lastMatchCell_ == 0) {
        lastMatchCell_ = endCell;
    }
    const Match match = Compare(outputs, expected, signal_.BeginCell() - expected, endCell);
    if (!match.valid) {
        return false;
    }
    ++stats_.measured;
    stats_.score = match.score;
    lastMatchCell_ = match.endCell;

    // The answer is the mean of its window, so it is the delay at the middle.
    const int64_t cell = match.endCell - match.windowCells / 2;
    const double surprise = match.hns - At(cell);
    const double follow =
        kFollowHns + kFollowDrift * static_cast<double>(std::max<int64_t>(0, cell - measuredCell_)) * HeardSignal::kCellHns;
    if (known_ && std::abs(surprise) <= follow) {
        const double cells = static_cast<double>(cell - measuredCell_);
        const double n = answers_ = std::min(answers_ + 1, kMaxAnswers);
        hns_ = At(cell) + surprise * 2.0 * (2.0 * n - 1.0) / (n * (n + 1.0));
        measuredCell_ = cell;
        if (cells >= static_cast<double>(kIntervalKnown) / 2) {
            constexpr double kMaxDrift = kDriftReach * HeardSignal::kCellHns;
            hnsPerCell_ = std::clamp(hnsPerCell_ + surprise * 6.0 / (n * (n + 1.0)) / cells, -kMaxDrift, kMaxDrift);
        }
        candidateCount_ = 0;
        returned_ = false;
        stats_.stream = match.stream;
        return false;
    }
    candidateCount_ = candidateCount_ > 0 && std::abs(match.hns - candidate_) <= kSameHns ? candidateCount_ + 1 : 1;
    candidate_ = match.hns;
    // A program found again on another output has begun anew there. On the same one a jump takes more to be believed.
    const bool anew = !known_ || (returned_ && match.stream != stats_.stream);
    if (!(anew && match.score >= kStrongScore) && candidateCount_ < (anew ? kConfirmFirst : kConfirmJump)) {
        return false;
    }
    if (known_) {
        ++stats_.jumps;
    }
    // A jump does not change the clocks, so the drift stays what it was for now.
    known_ = true;
    answers_ = kFirstAnswers;
    hns_ = match.hns;
    measuredCell_ = cell;
    candidateCount_ = 0;
    returned_ = false;
    stats_.stream = match.stream;
    return true;
}

}  // namespace ce::audio
