// Copyright 2026 Sendspin Contributors
// SPDX-License-Identifier: Apache-2.0

/// @file period_frame_queue.h
/// @brief Fixed-capacity thread-safe frame ring queue that decouples audio decoding/ASRC from
/// blocking ALSA/DSP writes while guaranteeing exact period-aligned output chunks (e.g. 768 frames
/// for Rockchip RKStudio).

#pragma once

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

namespace sendspin {

class PeriodFrameQueue {
public:
    PeriodFrameQueue() = default;

    /// @brief Resizes and clears the queue. Must be called when no consumer is actively popping.
    void reset(size_t capacity_frames, size_t frame_bytes) {
        std::lock_guard<std::mutex> lock(this->mu_);
        this->capacity_frames_ = capacity_frames == 0 ? 1U : capacity_frames;
        this->frame_bytes_ = frame_bytes == 0 ? 1U : frame_bytes;
        this->buf_.assign(this->capacity_frames_ * this->frame_bytes_, 0U);
        this->read_idx_ = 0;
        this->write_idx_ = 0;
        this->count_ = 0;
        this->draining_ = false;
        this->stopped_ = false;
    }

    /// @brief Pushes up to `frames` interleaved PCM frames into the ring queue.
    /// Waits up to `timeout_ms` if the queue is currently full.
    /// @return Number of frames accepted (0 only on stop or timeout while full).
    size_t push_frames(const uint8_t* src, size_t frames, uint32_t timeout_ms) {
        if (src == nullptr || frames == 0) {
            return 0;
        }
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        size_t pushed = 0;
        std::unique_lock<std::mutex> lock(this->mu_);
        while (pushed < frames && !this->stopped_ && !this->draining_) {
            if (this->count_ >= this->capacity_frames_) {
                if (timeout_ms == 0) {
                    break;
                }
                const auto now = std::chrono::steady_clock::now();
                if (now >= deadline) {
                    break;
                }
                this->cv_space_.wait_until(lock, deadline, [this]() {
                    return this->count_ < this->capacity_frames_ || this->stopped_ ||
                           this->draining_;
                });
                continue;
            }
            const size_t free_frames = this->capacity_frames_ - this->count_;
            const size_t take = std::min(frames - pushed, free_frames);
            const size_t first_part = std::min(take, this->capacity_frames_ - this->write_idx_);
            std::memcpy(this->buf_.data() + this->write_idx_ * this->frame_bytes_,
                        src + pushed * this->frame_bytes_, first_part * this->frame_bytes_);
            const size_t second_part = take - first_part;
            if (second_part > 0) {
                std::memcpy(this->buf_.data(),
                            src + (pushed + first_part) * this->frame_bytes_,
                            second_part * this->frame_bytes_);
            }
            this->write_idx_ = (this->write_idx_ + take) % this->capacity_frames_;
            this->count_ += take;
            pushed += take;
            this->cv_data_.notify_one();
        }
        return pushed;
    }

    /// @brief Pops exactly `exact_frames` into `dst`, blocking up to `wait_ms` if fewer frames are
    /// queued. Never returns a partial chunk.
    /// @return true if `exact_frames` were copied into `dst`, false on stop/drain-complete/timeout.
    bool pop_exact_frames(uint8_t* dst, size_t exact_frames, uint32_t wait_ms) {
        if (dst == nullptr || exact_frames == 0) {
            return false;
        }
        std::unique_lock<std::mutex> lock(this->mu_);
        if (this->count_ < exact_frames && !this->stopped_ && !this->draining_) {
            this->cv_data_.wait_for(lock, std::chrono::milliseconds(wait_ms), [this, exact_frames]() {
                return this->count_ >= exact_frames || this->stopped_ || this->draining_;
            });
        }
        if (this->stopped_ || this->count_ < exact_frames) {
            return false;
        }
        const size_t first_part = std::min(exact_frames, this->capacity_frames_ - this->read_idx_);
        std::memcpy(dst, this->buf_.data() + this->read_idx_ * this->frame_bytes_,
                    first_part * this->frame_bytes_);
        const size_t second_part = exact_frames - first_part;
        if (second_part > 0) {
            std::memcpy(dst + first_part * this->frame_bytes_, this->buf_.data(),
                        second_part * this->frame_bytes_);
        }
        this->read_idx_ = (this->read_idx_ + exact_frames) % this->capacity_frames_;
        this->count_ -= exact_frames;
        this->cv_space_.notify_one();
        return true;
    }

    /// @brief Drops all currently buffered frames immediately (e.g. on ALSA underrun recovery so
    /// stale pre-underrun samples never skew the new sync timeline).
    void clear() {
        std::lock_guard<std::mutex> lock(this->mu_);
        this->read_idx_ = 0;
        this->write_idx_ = 0;
        this->count_ = 0;
        this->cv_space_.notify_all();
    }

    /// @brief Marks end-of-stream so the consumer drains remaining complete periods and exits.
    void set_draining() {
        std::lock_guard<std::mutex> lock(this->mu_);
        this->draining_ = true;
        this->cv_data_.notify_all();
        this->cv_space_.notify_all();
    }

    /// @brief Immediately unblocks both producer and consumer for clean teardown.
    void stop() {
        std::lock_guard<std::mutex> lock(this->mu_);
        this->stopped_ = true;
        this->cv_data_.notify_all();
        this->cv_space_.notify_all();
    }

    bool is_stopped() const {
        std::lock_guard<std::mutex> lock(this->mu_);
        return this->stopped_;
    }

    bool is_draining() const {
        std::lock_guard<std::mutex> lock(this->mu_);
        return this->draining_;
    }

    size_t queued_frames() const {
        std::lock_guard<std::mutex> lock(this->mu_);
        return this->count_;
    }

private:
    mutable std::mutex mu_;
    std::condition_variable cv_data_;
    std::condition_variable cv_space_;
    std::vector<uint8_t> buf_{};
    size_t capacity_frames_{1};
    size_t frame_bytes_{1};
    size_t read_idx_{0};
    size_t write_idx_{0};
    size_t count_{0};
    bool draining_{false};
    bool stopped_{false};
};

}  // namespace sendspin
