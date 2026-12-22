// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 hakoniwa
// psola.h
//
// 声用のピッチ・フォルマント変換（PSOLA 方式、1 チャンネル分）。
//
//  1. YIN 法で声の周期（ピッチ）を測る
//  2. 声の 1 周期ごとに「目印（ピッチマーク）」を置く。前の周期との相関で位置を合わせるので、
//     目印が波形の同じ場所にそろい、切り貼りしてもつなぎ目が目立たない
//  3. 目印を中心に 2 周期分を窓で切り出し（グレイン）、新しいピッチの間隔で並べ直す
//     → 声の高さだけが変わり、声の響き（フォルマント）はそのまま残る
//  4. フォルマントはグレインを伸び縮みさせて動かす（縮める＝響きが上がる）
//  5. 無声音（さ行の子音など）は周期がないので、並べ替えずにそのまま通す
//
// フェーズボコーダと違って音を周波数に分解しないので、にじみ・二重に聞こえる感じ（位相のずれ）が出にくい。
// 遅延は約 32ms で固定。

#pragma once

#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#include "voice-shifter.h" // ShifterParams

namespace pf {

// 壊れた値（NaN・無限大・ありえない大きさ）と、処理が重くなるだけの極小値を 0 にする。
// /fp:fast では isfinite などの比較が省かれることがあるので、ビットの並びで見る
inline float clean_sample(float x) {
    uint32_t u;
    std::memcpy(&u, &x, sizeof u);
    u &= 0x7fffffffu;
    return u > 0x447a0000u /* 1000 */ || u < 0x26901d7du /* 1e-15 */ ? 0.0f : x;
}

// 音量などを動かしたときに、プツッと言わないようなめらかに追いかける（1 次のなまし 2 段、合わせて約 15ms）
class Smooth {
public:
    void init(double sample_rate) { k_ = (float)(1.0 - std::exp(-1.0 / (0.004 * sample_rate))); }
    void snap(float v) { a_ = b_ = v; }
    float next(float target) {
        if (b_ == target && a_ == target)
            return target;
        a_ += (target - a_) * k_;
        b_ += (a_ - b_) * k_;
        if (std::fabs(target - a_) < 1e-6f && std::fabs(target - b_) < 1e-6f)
            a_ = b_ = target;
        return b_;
    }

private:
    float k_ = 1.0f, a_ = 1.0f, b_ = 1.0f;
};

class PsolaShifter {
public:
    // latency_sec：遅延（秒）。短いほど遅れは減るが、低い声や声の出だしの扱いが苦しくなる
    void init(double sample_rate, double latency_sec = 0.032);
    void reset();
    void set_params(const ShifterParams &p) { params_ = p; }
    // in と out は同じ配列でもよい。
    // leader を渡すと、高さの検出とグレインの位置は leader が直前の process（同じ長さ）で決めたものをそのまま使う。
    // ステレオの左右をそろえるためのもの。leader とは同時に reset し、いつも同じ長さずつ処理していること
    void process(const float *in, float *out, int frames, const PsolaShifter *leader = nullptr);
    // leader の検出状態を引き継いで、ここから先は自分で検出する
    void adopt_analysis(const PsolaShifter &leader);
    // 一度に process してよい長さ（leader として使うとき）
    static constexpr int kMaxLinkedFrames = 256;

    // ピッチ検出用に間引いた信号（約 8kHz）。decimated(0) がいちばん新しい
    int64_t decimated_count() const { return nd_; }
    float decimated(int64_t back) const { return dbuf_[(size_t)((nd_ - 1 - back) & dmask_)]; }
    int latency() const { return latency_; }
    bool ready() const { return latency_ > 0; }

    // テスト用：いま有声音と判定しているか・測った周期（サンプル）
    bool voiced() const { return voiced_; }
    float period() const { return period_; }

private:
    struct Mark {
        double pos;  // 入力上の位置（サンプル）
        float period; // この目印の周期（サンプル）
        bool voiced;
    };
    // 1 つのグレインをどこからどこへ、どんな窓で足すか
    struct Grain {
        int64_t n;   // 置いた時点の n_
        double src, dst; // 中心の位置（入力側・出力側）
        double step; // 読み出しの速さ（フォルマントの倍率）
        double half_l, half_r, gain;
    };

    void push_input(float x, bool detect);
    void render_grain(const Grain &g);
    void run_pitch_detection();
    void make_marks();
    void place_grain();
    float at(int64_t i) const { return in_[(size_t)(i & mask_)]; }
    float interp(double pos) const;
    double align_to_previous(const Mark &prev, double predicted, float period);

    ShifterParams params_;
    double sr_ = 48000.0;
    int latency_ = 0;
    int64_t mask_ = 0;
    int64_t n_ = 0; // これまでに入った入力サンプル数

    std::vector<float> in_, lp_, acc_;
    float lp1_ = 0, lp2_ = 0, lp_a_ = 0;

    // ピッチ検出（間引いた信号で YIN）
    int dec_ = 1, dec_phase_ = 0;
    std::vector<float> fir_;
    std::vector<float> dbuf_; // 間引いた信号（リング）
    int64_t nd_ = 0;
    int dmask_ = 0;
    int yin_w_ = 0, tau_min_ = 0, tau_max_ = 0, yin_hop_ = 0, yin_count_ = 0;
    std::vector<float> ydiff_, ynorm_;
    std::vector<double> scores_;
    bool voiced_ = false;
    float period_ = 0.0f;     // 検出した周期（入力のサンプル単位）
    float recent_[3] = {0, 0, 0};
    int recent_n_ = 0;
    int hold_left_ = 0; // 有声の判定が外れても有声のまま保つ残り（間引いた信号のサンプル数）

    // ピッチマークとグレイン
    std::vector<Mark> marks_;   // 古い順。確保は init だけ（音声スレッドでは確保しない）
    std::vector<Grain> grains_; // 直前の process で置いたグレイン（leader として使われるとき用）
    float unvoiced_period_ = 240.0f;
    float min_period_ = 50.0f, max_period_ = 700.0f;
    double cap_half_ = 768.0; // グレインの半分の長さの上限
    double lead_ = 768.0;     // 次のグレインを、出力位置のどれだけ手前で置くか
    double next_grain_ = 0.0;  // 次のグレインを置く位置（入力と同じ時間軸）
    float pitch_s_ = 1.0f, formant_s_ = 1.0f; // なめらかに追いかける現在値
    Smooth mix_s_, gain_s_;
};

} // namespace pf
