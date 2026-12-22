// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 hakoniwa
// voice-filter.cpp
//
// 仕組みは voice-filter.h の冒頭を参照。

#include "voice-filter.h"

#include <algorithm>
#include <cmath>

namespace pf {

namespace {

constexpr int kGrid = PsolaShifter::kMaxLinkedFrames;

} // namespace

// ---------------------------------------------------------------- ShifterBank

ShifterBank::ShifterBank(double sample_rate, int channels, double latency_sec, const ShifterParams &p)
    : ch_((size_t)std::max(1, channels)), link_(ch_.size()) {
    for (auto &c : ch_) {
        c.set_params(p);
        c.init(sample_rate, latency_sec);
    }
    const double fs_d = sample_rate / std::max(1L, std::lround(sample_rate / 8000.0));
    lag_ = std::clamp((int)std::lround(fs_d * 0.001), 1, kMaxLag);
    decay_ = std::exp(-kGrid / (sample_rate * 0.08));
}

void ShifterBank::reset() {
    for (auto &c : ch_)
        c.reset();
    for (auto &l : link_)
        l = Link();
    leader_ = 0;
    seen_ = 0;
    blocks_ = 0;
}

void ShifterBank::set_params(const ShifterParams &p) {
    for (auto &c : ch_)
        c.set_params(p);
}

void ShifterBank::clear_stats() {
    for (auto &l : link_) {
        std::fill(std::begin(l.cross), std::end(l.cross), 0.0);
        l.own = l.ref = 0;
    }
    blocks_ = 0;
}

void ShifterBank::process(float *const *data, int frames, bool relink) {
    const PsolaShifter *lead = data[leader_] ? &ch_[(size_t)leader_] : nullptr;
    if (lead)
        ch_[(size_t)leader_].process(data[leader_], data[leader_], frames);
    for (int c = 0; c < (int)ch_.size(); ++c)
        if (c != leader_ && data[c])
            ch_[(size_t)c].process(data[c], data[c], frames, link_[(size_t)c].linked ? lead : nullptr);
    if (relink && lead && ch_.size() > 1)
        update_links(data);
}

// 親を選び直し、各チャンネルが親と同じ声かどうかを相関で決める
void ShifterBank::update_links(float *const *data) {
    const PsolaShifter &lead = ch_[(size_t)leader_];
    const int n = (int)(lead.decimated_count() - seen_);
    seen_ = lead.decimated_count();
    ++blocks_;

    int loudest = leader_;
    for (int c = 0; c < (int)ch_.size(); ++c) {
        if (!data[c])
            continue;
        Link &l = link_[(size_t)c];
        const PsolaShifter &s = ch_[(size_t)c];
        double e = 0;
        for (int j = 0; j < n; ++j)
            e += (double)s.decimated(j) * s.decimated(j);
        l.energy = l.energy * decay_ + e;
        if (l.energy > link_[(size_t)loudest].energy)
            loudest = c;
        if (c == leader_)
            continue;
        // 親は lag_ だけ前を中心にとり、相手を前後にずらして比べる
        double ref = 0, own = 0;
        for (int j = lag_; j < n + lag_; ++j) {
            ref += (double)lead.decimated(j) * lead.decimated(j);
            own += (double)s.decimated(j) * s.decimated(j);
        }
        l.ref = l.ref * decay_ + ref;
        l.own = l.own * decay_ + own;
        for (int d = -lag_; d <= lag_; ++d) {
            double x = 0;
            for (int j = 0; j < n; ++j)
                x += (double)lead.decimated(j + lag_) * s.decimated(j + lag_ + d);
            l.cross[d + lag_] = l.cross[d + lag_] * decay_ + x;
        }
    }

    // 6dB 以上大きいチャンネルが現れたら、そちらを親にする
    if (loudest != leader_ && link_[(size_t)loudest].energy > 4.0 * link_[(size_t)leader_].energy) {
        const bool same_voice = link_[(size_t)loudest].linked;
        for (int c = 0; c < (int)ch_.size(); ++c) {
            Link &l = link_[(size_t)c];
            if (c == leader_) {
                l.linked = same_voice;
            } else if (l.linked && (c == loudest || !same_voice)) {
                ch_[(size_t)c].adopt_analysis(lead);
                l.linked = same_voice;
            }
        }
        leader_ = loudest;
        clear_stats();
        return;
    }

    // -60dBFS より小さい所は雑音だけなので決め直さない
    const double window = (double)n / (1.0 - decay_);
    const double quiet = 1e-6 * window;
    if (blocks_ < 4)
        return;
    for (int c = 0; c < (int)ch_.size(); ++c) {
        Link &l = link_[(size_t)c];
        if (c == leader_ || !data[c] || l.ref < quiet || l.own < quiet)
            continue;
        double best = 0;
        for (int d = 0; d <= 2 * lag_; ++d)
            best = std::max(best, std::fabs(l.cross[d])); // 逆相でも同じ声
        best /= std::sqrt(l.ref * l.own);
        if (l.linked && best < 0.6) {
            ch_[(size_t)c].adopt_analysis(lead);
            l.linked = false;
        } else if (!l.linked && best > 0.85) {
            l.linked = true;
        }
    }
}

// ---------------------------------------------------------------- VoiceFilter

VoiceFilter::VoiceFilter(double sample_rate, int channels, double latency_sec, const ShifterParams &p, float mid_gain)
    : sr_(sample_rate > 0 ? sample_rate : 48000.0), channels_(std::max(1, channels)), params_(p), mid_gain_(mid_gain),
      eq_((size_t)channels_), mid_((size_t)channels_),
      cur_(std::make_unique<ShifterBank>(sr_, channels_, latency_sec, p)),
      tmp_((size_t)channels_, std::vector<float>(kGrid)) {
    for (int c = 0; c < channels_; ++c) {
        eq_[(size_t)c].init(sr_);
        mid_[(size_t)c].init(sr_);
        mid_[(size_t)c].snap(mid_gain_);
    }
    fade_ = std::max<int64_t>(1, std::llround(sr_ * 0.02));
}

void VoiceFilter::set_params(const ShifterParams &p, float mid_gain) {
    params_ = p;
    mid_gain_ = mid_gain;
    for (auto *b : {cur_.get(), next_.get(), queued_.get()})
        if (b)
            b->set_params(p);
}

void VoiceFilter::switch_bank(std::unique_ptr<ShifterBank> bank, std::vector<std::unique_ptr<ShifterBank>> &trash) {
    for (auto &d : done_)
        if (d)
            trash.push_back(std::move(d));
    if (next_) { // 入れ替えの途中なら、終わってから始める
        if (queued_)
            trash.push_back(std::move(queued_));
        queued_ = std::move(bank);
    } else {
        next_ = std::move(bank);
        fade_pos_ = 0;
    }
}

void VoiceFilter::reset() {
    cur_->reset();
    if (next_)
        next_->reset();
    fade_pos_ = 0;
    grid_ = 0;
    for (int c = 0; c < channels_; ++c) {
        eq_[(size_t)c].reset();
        mid_[(size_t)c].snap(mid_gain_);
    }
}

void VoiceFilter::process(float *const *data, int frames) {
    constexpr int kMaxCh = 64;
    float *p[kMaxCh] = {}, *t[kMaxCh] = {};
    const int chs = std::min(channels_, kMaxCh);
    for (int done = 0; done < frames;) {
        const int n = std::min(frames - done, kGrid - grid_);
        for (int c = 0; c < chs; ++c) {
            p[c] = data[c] ? data[c] + done : nullptr;
            t[c] = data[c] ? tmp_[(size_t)c].data() : nullptr;
            if (!p[c])
                continue;
            // 中域が 1 倍なら、3 サンプル遅れるだけで元の音のまま。切り替えでプツッと言わないよう、いつも通しておく
            for (int i = 0; i < n; ++i)
                p[c][i] = eq_[(size_t)c].process(clean_sample(p[c][i]), 1.0f, mid_[(size_t)c].next(mid_gain_), 1.0f);
            if (next_)
                std::copy(p[c], p[c] + n, t[c]);
        }
        const bool relink = grid_ + n == kGrid;
        cur_->process(p, n, relink);
        if (next_) {
            next_->process(t, n, relink);
            // 新しい方は、中身が埋まって高さの検出が落ち着くまで聞かせない
            const int64_t warm = next_->latency() + std::llround(sr_ * 0.08);
            for (int i = 0; i < n; ++i) {
                const float w = std::clamp((float)(fade_pos_ + i - warm) / (float)fade_, 0.0f, 1.0f);
                const float s = w * w * (3.0f - 2.0f * w);
                for (int c = 0; c < chs; ++c)
                    if (p[c])
                        p[c][i] += (t[c][i] - p[c][i]) * s;
            }
            fade_pos_ += n;
            if (fade_pos_ >= warm + fade_) {
                done_[done_[0] ? 1 : 0] = std::move(cur_);
                cur_ = std::move(next_);
                next_ = std::move(queued_);
                fade_pos_ = 0;
            }
        }
        grid_ = (grid_ + n) % kGrid;
        done += n;
    }
}

} // namespace pf
