#pragma once
// Progress: how far a long command has come, as JSON lines on stderr (a command's --progress), for a script driving it
// (the stage's tree2.py draws a bar from them). Stdout stays the command's result, byte for byte.
//
// One object per line, nothing else on it:
//   {"vgprogress":1,"cmd":"cids recipes","phase":"check","phase_n":3,"phase_total":4,"done":120,"total":400,
//    "bytes_done":5242880,"bytes_total":-1,"current":"textures/a.dds","t":12.345}
// total and bytes_total are -1 while they are not known. A line when the work starts (the first phase, done 0), one at
// every change of phase (the phase before ending on its last counts), between them at most one per Interval (only an
// Add reads the clock: no thread, no timer), and a last one with "final":true when the work ends (Finish, or the
// destructor when the work stopped on an error).
//
// Thread-safe: workers may Add at once; one lock, and every line is written whole by one call.

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

class Progress
{
public:
    using Sink = std::function<void(const std::string &Line)>;   // a whole line, its '\n' included
    using Clock = std::function<double()>;                         // seconds, never going back

    //Cmd: the command's name; Phases: its phases in order (phase_n is a name's place in it, phase_total its size). The
    //start line is written here. Out: stderr when empty; Now: steady time when empty (tests pass their own of both).
    Progress(std::string Cmd, std::vector<std::string> Phases, Sink Out = {}, Clock Now = {}, double Interval = 0.3);
    ~Progress();
    Progress(const Progress &) = delete;
    Progress &operator=(const Progress &) = delete;

    //The work is in phase Name now, with these totals (-1: not known): a line at once. Another phase starts its counts
    //at 0 (the phase before gets its last counts written first, when they moved since its last line, so a bar drawn
    //from them ends full); the same one again keeps them (its totals became known).
    void Phase(std::string_view Name, int64_t Total = -1, int64_t BytesTotal = -1);
    //More of the phase's work found (its totals grow by these; a total not known stays so).
    void AddTotal(int64_t Items, int64_t Bytes = 0);
    //Items and bytes done; Current (when not empty): what it is at now, a short path or a CID. A line when Interval has
    //passed since the last one.
    void Add(int64_t Items, int64_t Bytes = 0, std::string_view Current = {});
    //The last line ("final":true), once; nothing after it.
    void Finish();

    //A part of the work run inside the caller's phase (validate's completeness, a package's recipes at a time): while
    //nested, Phase and AddTotal are the part's own and change nothing here, and an Add counts its bytes and its current
    //item but not its items (the caller counts its own). Nests (a count).
    void Nest(bool On);

private:
    void Emit(double T, bool Final);                               // (the lock held)

    std::string Cmd_;
    std::vector<std::string> Phases_;
    Sink Out_;
    Clock Now_;
    double Interval_, Last_ = 0;
    std::mutex Mu_;
    std::string Phase_, Current_;
    int PhaseN_ = 0, Nested_ = 0;
    int64_t Done_ = 0, Total_ = -1, BytesDone_ = 0, BytesTotal_ = -1;
    bool Finished_ = false, Moved_ = false;                        // (Moved_: counts or totals changed since the last line)
};
