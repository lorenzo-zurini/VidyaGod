#include "progress.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <iostream>

namespace
{
//What a line shows of the current item: its end, when long (a line stays well under a pipe's atomic write)
constexpr size_t kCurrentMax = 200;
}

Progress::Progress(std::string Cmd, std::vector<std::string> Phases, Sink Out, Clock Now, double Interval)
    : Cmd_(std::move(Cmd)), Phases_(std::move(Phases)), Out_(std::move(Out)), Now_(std::move(Now)), Interval_(Interval)
{
    if (!Out_) Out_ = [](const std::string &L) { std::cerr << L << std::flush; };   // (one write, as the log's lines)
    if (!Now_)
    {
        const auto T0 = std::chrono::steady_clock::now();
        Now_ = [T0] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - T0).count(); };
    }
    else { const double T0 = Now_(); Clock Inner = std::move(Now_); Now_ = [Inner, T0] { return Inner() - T0; }; }
    std::lock_guard<std::mutex> G(Mu_);
    if (!Phases_.empty()) { Phase_ = Phases_[0]; PhaseN_ = 1; }
    Emit(Now_(), false);
}

Progress::~Progress() { Finish(); }

void Progress::Phase(std::string_view Name, int64_t Total, int64_t BytesTotal)
{
    std::lock_guard<std::mutex> G(Mu_);
    if (Finished_ || Nested_) return;
    if (Name != Phase_)
    {
        if (Moved_) Emit(Now_(), false);
        Phase_ = std::string(Name);
        const auto It = std::find(Phases_.begin(), Phases_.end(), Phase_);
        if (It == Phases_.end()) Phases_.push_back(Phase_);              // (a phase the command did not name: counted last)
        PhaseN_ = static_cast<int>(std::find(Phases_.begin(), Phases_.end(), Phase_) - Phases_.begin()) + 1;
        Done_ = 0; BytesDone_ = 0; Current_.clear();
    }
    Total_ = Total; BytesTotal_ = BytesTotal;
    Emit(Now_(), false);
}

void Progress::AddTotal(int64_t Items, int64_t Bytes)
{
    std::lock_guard<std::mutex> G(Mu_);
    if (Finished_ || Nested_) return;
    if (Total_ >= 0) Total_ += Items;
    if (BytesTotal_ >= 0) BytesTotal_ += Bytes;
    Moved_ = Moved_ || (Total_ >= 0 && Items) || (BytesTotal_ >= 0 && Bytes);   // (a phase ends on its totals as they settled)
}

void Progress::Add(int64_t Items, int64_t Bytes, std::string_view Current)
{
    const double T = Now_();
    std::lock_guard<std::mutex> G(Mu_);
    if (Finished_) return;
    if (!Nested_) Done_ += Items;
    BytesDone_ += Bytes;
    if (!Current.empty()) Current_.assign(Current.data(), Current.size());
    Moved_ = true;
    if (T - Last_ >= Interval_) Emit(T, false);
}

void Progress::Finish()
{
    std::lock_guard<std::mutex> G(Mu_);
    if (Finished_) return;
    Emit(Now_(), true);
    Finished_ = true;
}

void Progress::Nest(bool On)
{
    std::lock_guard<std::mutex> G(Mu_);
    Nested_ = std::max(0, Nested_ + (On ? 1 : -1));
}

void Progress::Emit(double T, bool Final)
{
    Last_ = T;
    Moved_ = false;
    std::string Cur = Current_;
    if (Cur.size() > kCurrentMax) Cur = "..." + Cur.substr(Cur.size() - kCurrentMax);
    //(a path need not be UTF-8: what does not read as it is replaced, never a throw)
    const auto Str = [](const std::string &S) { return nlohmann::json(S).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace); };
    //seconds to the millisecond, written by hand: printf's %f follows the locale (a decimal comma is no JSON)
    const long long Ms = std::llround((T < 0 ? 0.0 : T) * 1000.0);
    char Tb[40];
    std::snprintf(Tb, sizeof Tb, "%lld.%03lld", Ms / 1000, Ms % 1000);
    std::string L;
    L.reserve(256 + Cur.size());
    L += "{\"vgprogress\":1,\"cmd\":" + Str(Cmd_) + ",\"phase\":" + Str(Phase_) + ",\"phase_n\":" + std::to_string(PhaseN_)
       + ",\"phase_total\":" + std::to_string(Phases_.size()) + ",\"done\":" + std::to_string(Done_) + ",\"total\":" + std::to_string(Total_)
       + ",\"bytes_done\":" + std::to_string(BytesDone_) + ",\"bytes_total\":" + std::to_string(BytesTotal_)
       + ",\"current\":" + Str(Cur) + ",\"t\":" + Tb;
    if (Final) L += ",\"final\":true";
    L += "}\n";
    Out_(L);
}
