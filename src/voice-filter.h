// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 hakoniwa
// voice-filter.h
//
// フィルタ 1 つぶんの音の流れ（全チャンネル）。OBS には依存しない。
//   3 バンドイコライザ（ぱきっと・はっきり）→ PSOLA
//
//  ・ステレオの声は、いちばん大きいチャンネル（親）で高さを測り、同じ声が入っているチャンネル（子）は
//    親と同じ位置で切り貼りする。別々に切り貼りすると左右の位相がばらばらになり、定位がふらつくため。
//    別の人の声など、似ていないチャンネルはそれぞれ自分で測る
//  ・遅延（処理モード）を変えるときは、新しい方を裏で温めてからなめらかに入れ替える
//  ・process はメモリの確保も解放もしない

#pragma once

#include <memory>
#include <vector>

#include "psola.h"
#include "three-band-eq.h"

namespace pf {

// 同じ遅延で動く全チャンネル分の PSOLA
class ShifterBank {
public:
    ShifterBank(double sample_rate, int channels, double latency_sec, const ShifterParams &p);
    void reset();
    void set_params(const ShifterParams &p);
    // frames は PsolaShifter::kMaxLinkedFrames まで。null のチャンネルは飛ばす
    // relink = true の回に、どのチャンネルが同じ声かを決め直す（一定の間隔で呼ぶこと）
    void process(float *const *data, int frames, bool relink);
    int latency() const { return ch_[0].latency(); }

private:
    static constexpr int kMaxLag = 16;
    struct Link {
        bool linked = true; // 親と同じ位置で切り貼りしているか
        double energy = 0, cross[2 * kMaxLag + 1] = {}, own = 0, ref = 0;
    };
    void update_links(float *const *data);
    void clear_stats();

    std::vector<PsolaShifter> ch_;
    std::vector<Link> link_;
    int leader_ = 0;
    int lag_ = 8;          // 左右の時間差として見る範囲（間引いた信号のサンプル数、約 1ms）
    double decay_ = 0.9;
    int64_t seen_ = 0;     // 似ているかどうかの計算に使い終えた、間引いた信号の数
    int blocks_ = 0;       // 親が決まってから数えたブロック数
};

class VoiceFilter {
public:
    VoiceFilter(double sample_rate, int channels, double latency_sec, const ShifterParams &p, float mid_gain);
    void set_params(const ShifterParams &p, float mid_gain);
    // 遅延を変える。bank は同じサンプルレート・チャンネル数で作ったもの。
    // 使い終わったもの（あれば）を trash に渡すので、呼ぶ側が音声スレッドの外で捨てる
    void switch_bank(std::unique_ptr<ShifterBank> bank, std::vector<std::unique_ptr<ShifterBank>> &trash);
    void reset();
    void process(float *const *data, int frames);

private:
    double sr_;
    int channels_;
    ShifterParams params_;
    float mid_gain_;
    std::vector<ThreeBandEq> eq_;
    std::vector<Smooth> mid_;

    std::unique_ptr<ShifterBank> cur_, next_, queued_, done_[2];
    int64_t fade_pos_ = 0; // next_ を動かし始めてからのサンプル数
    int64_t warm_ = 0, fade_ = 1;
    int grid_ = 0;         // ブロックの長さが変わっても同じ所で区切るための位置
    std::vector<std::vector<float>> tmp_;
};

} // namespace pf
