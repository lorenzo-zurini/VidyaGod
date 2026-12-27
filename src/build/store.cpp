#include "store.h"
#include "cid.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <filesystem>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <queue>

namespace Build
{

namespace fs = std::filesystem;

// ---- keys ----------------------------------------------------------------------------------------------------------

namespace {

int B32(char C) { if (C >= 'a' && C <= 'z') return C - 'a'; if (C >= '2' && C <= '7') return C - '2' + 26; return -1; }
const char *B58 = "123456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz";

bool Base32Decode(std::string_view S, std::string *Out)
{
    uint32_t Buf = 0; int Bits = 0;
    for (char C : S)
    {
        const int V = B32(C);
        if (V < 0) return false;
        Buf = (Buf << 5) | uint32_t(V); Bits += 5;
        if (Bits >= 8) { Out->push_back(static_cast<char>(Buf >> (Bits - 8))); Bits -= 8; }
    }
    return true;
}

bool Base58Decode(std::string_view S, std::string *Out)
{
    std::vector<unsigned char> N;                      // big-endian base-256 number
    for (char C : S)
    {
        const char *P = std::strchr(B58, C);
        if (!P || !C) return false;
        uint32_t Carry = static_cast<uint32_t>(P - B58);
        for (auto It = N.rbegin(); It != N.rend(); ++It) { const uint32_t V = uint32_t(*It) * 58 + Carry; *It = static_cast<unsigned char>(V); Carry = V >> 8; }
        while (Carry) { N.insert(N.begin(), static_cast<unsigned char>(Carry)); Carry >>= 8; }
    }
    for (char C : S) { if (C != '1') break; N.insert(N.begin(), 0); }
    Out->assign(N.begin(), N.end());
    return true;
}

std::string Base32Encode(const unsigned char *P, size_t N)
{
    static const char *A = "abcdefghijklmnopqrstuvwxyz234567";
    std::string O; uint32_t Buf = 0; int Bits = 0;
    for (size_t I = 0; I < N; ++I) { Buf = (Buf << 8) | P[I]; Bits += 8; while (Bits >= 5) { O += A[(Buf >> (Bits - 5)) & 31]; Bits -= 5; } }
    if (Bits > 0) O += A[(Buf << (5 - Bits)) & 31];
    return O;
}

std::string Base58Encode(const unsigned char *P, size_t N)
{
    std::vector<unsigned char> D(P, P + N);
    size_t Zeros = 0; while (Zeros < D.size() && D[Zeros] == 0) ++Zeros;
    std::string Out;
    std::vector<unsigned char> Num(D.begin() + static_cast<long>(Zeros), D.end());
    while (!Num.empty())
    {
        std::vector<unsigned char> Q; uint32_t R = 0;
        for (unsigned char X : Num) { const uint32_t V = R * 256 + X; const unsigned char Qd = static_cast<unsigned char>(V / 58); R = V % 58; if (!Q.empty() || Qd) Q.push_back(Qd); }
        Out.push_back(B58[R]); Num.swap(Q);
    }
    Out.append(Zeros, '1');
    return std::string(Out.rbegin(), Out.rend());
}

} // namespace

bool KeyOfCid(std::string_view C, Key *Out)
{
    std::string Raw;
    if (C.size() == 59 && C[0] == 'b' && Base32Decode(C.substr(1), &Raw) && Raw.size() == 36 && Raw.compare(0, 4, std::string("\x01\x55\x12\x20", 4)) == 0)
    {
        Out->B[0] = KindRaw;
        std::memcpy(Out->B.data() + 1, Raw.data() + 4, 32);
        return true;
    }
    Raw.clear();
    if (C.size() == 46 && C[0] == 'Q' && C[1] == 'm' && Base58Decode(C, &Raw) && Raw.size() == 34 && Raw[0] == '\x12' && Raw[1] == '\x20')
    {
        Out->B[0] = KindDagPb;
        std::memcpy(Out->B.data() + 1, Raw.data() + 2, 32);
        return true;
    }
    return false;
}

std::string CidOfKey(const Key &K)
{
    if (K.B[0] == KindRaw)
    {
        unsigned char Raw[36] = { 0x01, 0x55, 0x12, 0x20 };
        std::memcpy(Raw + 4, K.B.data() + 1, 32);
        return "b" + Base32Encode(Raw, sizeof Raw);
    }
    if (K.B[0] == KindDagPb)
    {
        unsigned char Mh[34] = { 0x12, 0x20 };
        std::memcpy(Mh + 2, K.B.data() + 1, 32);
        return Base58Encode(Mh, sizeof Mh);
    }
    return std::string();
}

Key KeyOf(unsigned char Kind, std::string_view Bytes)
{
    Key K;
    K.B[0] = Kind;
    Cid::Sha256Into(Bytes.data(), Bytes.size(), K.B.data() + 1);
    return K;
}

// ---- run files -----------------------------------------------------------------------------------------------------
//
//  0  "VGSTORE1"   8  records N (u64)   16  bloom bytes M (u64, a multiple of 8)   24  heap offset H (u64)
//  32 bloom (M bytes)   then N entries of 48 bytes: key (33), live (1), 0 (2), value length (u32), value offset (u64,
//  from H)   then the values. Little-endian, as the machines it runs on are.

namespace {

constexpr char Magic[8] = { 'V', 'G', 'S', 'T', 'O', 'R', 'E', '1' };
constexpr size_t HeaderBytes = 32, EntryBytes = 48, BloomHashes = 7, BloomBitsPerKey = 10;

struct Entry
{
    unsigned char Key[33];
    unsigned char Live;
    unsigned char Pad[2];
    uint32_t Len;
    uint64_t Off;
};
static_assert(sizeof(Entry) == EntryBytes, "a run entry is 48 bytes");

uint64_t Load64(const unsigned char *P) { uint64_t V; std::memcpy(&V, P, 8); return V; }

void BloomBits(const unsigned char *K, uint64_t Bits, uint64_t Out[BloomHashes])
{
    const uint64_t H1 = Load64(K + 1), H2 = Load64(K + 9) | 1;     // the digest is already uniform
    for (size_t I = 0; I < BloomHashes; ++I) Out[I] = (H1 + I * H2) % Bits;
}

bool WriteAll(int Fd, const void *P, size_t N)
{
    const auto *C = static_cast<const char *>(P);
    while (N) { const ssize_t W = ::write(Fd, C, N); if (W < 0) { if (errno == EINTR) continue; return false; } C += W; N -= static_cast<size_t>(W); }
    return true;
}

} // namespace

struct Table::Run
{
    std::string Path;
    uint64_t Seq = 0;
    const unsigned char *Map = nullptr;
    size_t Size = 0;
    uint64_t N = 0, BloomBytes = 0, Heap = 0;
    const unsigned char *Bloom = nullptr;
    const Entry *Entries = nullptr;

    ~Run() { if (Map) ::munmap(const_cast<unsigned char *>(Map), Size); }

    bool MayHave(const Key &K) const
    {
        if (!BloomBytes) return true;
        uint64_t Bits[BloomHashes];
        BloomBits(K.B.data(), BloomBytes * 8, Bits);
        for (uint64_t B : Bits) if (!(Bloom[B >> 3] & (1u << (B & 7)))) return false;
        return true;
    }
    // The index of K's entry, or N.
    uint64_t Find(const Key &K) const
    {
        uint64_t Lo = 0, Hi = N;
        while (Lo < Hi)
        {
            const uint64_t Mid = (Lo + Hi) / 2;
            const int C = std::memcmp(Entries[Mid].Key, K.B.data(), 33);
            if (C < 0) Lo = Mid + 1; else Hi = Mid;
        }
        return Lo < N && std::memcmp(Entries[Lo].Key, K.B.data(), 33) == 0 ? Lo : N;
    }
    std::string_view Value(uint64_t I) const { return std::string_view(reinterpret_cast<const char *>(Map + Heap + Entries[I].Off), Entries[I].Len); }

    static std::shared_ptr<const Run> Open(const std::string &Path, uint64_t Seq, std::string *Error)
    {
        auto R = std::make_shared<Run>();
        R->Path = Path; R->Seq = Seq;
        const int Fd = ::open(Path.c_str(), O_RDONLY | O_CLOEXEC);
        if (Fd < 0) { if (Error) *Error = Path + ": " + std::strerror(errno); return nullptr; }
        struct stat St {};
        ::fstat(Fd, &St);
        R->Size = static_cast<size_t>(St.st_size);
        if (R->Size < HeaderBytes) { ::close(Fd); if (Error) *Error = Path + ": too short to be a run"; return nullptr; }
        void *M = ::mmap(nullptr, R->Size, PROT_READ, MAP_SHARED, Fd, 0);
        ::close(Fd);
        if (M == MAP_FAILED) { if (Error) *Error = Path + ": " + std::strerror(errno); return nullptr; }
        R->Map = static_cast<const unsigned char *>(M);
        if (std::memcmp(R->Map, Magic, 8) != 0) { if (Error) *Error = Path + ": not a store run"; return nullptr; }
        R->N = Load64(R->Map + 8); R->BloomBytes = Load64(R->Map + 16); R->Heap = Load64(R->Map + 24);
        const uint64_t IndexEnd = HeaderBytes + R->BloomBytes + R->N * EntryBytes;
        if (IndexEnd > R->Size || R->Heap != IndexEnd) { if (Error) *Error = Path + ": its sizes do not add up"; return nullptr; }
        R->Bloom = R->Map + HeaderBytes;
        R->Entries = reinterpret_cast<const Entry *>(R->Map + HeaderBytes + R->BloomBytes);
        for (uint64_t I = 0; I < R->N; ++I)          // every value must lie inside the file
            if (R->Heap + R->Entries[I].Off + R->Entries[I].Len > R->Size) { if (Error) *Error = Path + ": a value runs past its end"; return nullptr; }
        ::madvise(const_cast<unsigned char *>(R->Map), R->Size, MADV_RANDOM);
        return R;
    }
};

// ---- the table -----------------------------------------------------------------------------------------------------

Table::Table(std::string D) : Dir(std::move(D)), Runs(std::make_shared<std::vector<std::shared_ptr<const Run>>>()) {}

Table::~Table()
{
    std::string Ignored;
    Flush(&Ignored);
    if (LockFd >= 0) ::close(LockFd);
}

std::unique_ptr<Table> Table::Open(const std::string &Dir, std::string *Error)
{
    std::error_code Ec;
    fs::create_directories(Dir, Ec);
    std::unique_ptr<Table> T(new Table(Dir));
    T->LockFd = ::open((Dir + "/lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (T->LockFd < 0 || ::flock(T->LockFd, LOCK_EX | LOCK_NB) != 0)
    {
        if (Error) *Error = Dir + ": the store is in use by another process";
        return nullptr;
    }
    if (!T->Load(Error)) return nullptr;
    return T;
}

bool Table::Load(std::string *Error)
{
    std::vector<std::pair<uint64_t, std::string>> Found;
    std::error_code Ec;
    for (const auto &E : fs::directory_iterator(Dir, Ec))
    {
        const std::string N = E.path().filename().string();
        if (N.size() == 16 && N.compare(12, 4, ".run") == 0 && N.find_first_not_of("0123456789") == 12)
            Found.emplace_back(std::stoull(N.substr(0, 12)), E.path().string());
        else if (N.find(".tmp") != std::string::npos) fs::remove(E.path(), Ec);     // a run a crash left half written
    }
    std::sort(Found.begin(), Found.end(), [](const auto &A, const auto &B) { return A.first > B.first; });
    auto L = std::make_shared<std::vector<std::shared_ptr<const Run>>>();
    for (const auto &[Seq, Path] : Found)
    {
        auto R = Run::Open(Path, Seq, Error);
        if (!R) return false;
        L->push_back(std::move(R));
        NextSeq = std::max(NextSeq, Seq + 1);
    }
    Runs = std::move(L);
    return true;
}

void Table::Put(const Key &K, std::string_view V)
{
    bool Full = false;
    {
        std::lock_guard<std::mutex> G(Mu);
        const auto [It, New] = Buffer.try_emplace(K);
        BufferSize += (New ? EntryBytes : 0) + V.size() - It->second.second.size();
        It->second = { true, std::string(V) };
        Full = BufferSize >= BufferBytes;
    }
    if (Full) { std::string Ignored; Flush(&Ignored); }
}

void Table::Erase(const Key &K)
{
    std::lock_guard<std::mutex> G(Mu);
    const auto [It, New] = Buffer.try_emplace(K);
    BufferSize += (New ? EntryBytes : 0) - It->second.second.size();
    It->second = { false, std::string() };
}

bool Table::Get(const Key &K, std::string *Value) const
{
    std::shared_ptr<const std::vector<std::shared_ptr<const Run>>> L;
    {
        std::lock_guard<std::mutex> G(Mu);
        const auto It = Buffer.find(K);
        if (It != Buffer.end())
        {
            if (!It->second.first) return false;
            if (Value) *Value = It->second.second;
            return true;
        }
        L = Runs;
    }
    for (const auto &R : *L)
    {
        if (!R->MayHave(K)) continue;
        const uint64_t I = R->Find(K);
        if (I == R->N) continue;
        Reads.fetch_add(1, std::memory_order_relaxed);
        if (!R->Entries[I].Live) return false;
        if (Value) *Value = std::string(R->Value(I));
        return true;
    }
    return false;
}

size_t Table::RunCount() const { std::lock_guard<std::mutex> G(Mu); return Runs->size(); }

// Writes records given in key order as run Seq: index and values go to two temporary files as they come, the Bloom
// filter is made from the index once the count is known, and the run is assembled, synced and renamed into place. RAM:
// the Bloom filter (10 bits a record) and nothing else, however many records.
namespace {
struct RunWriter
{
    std::string Dir, Final, IdxPath, HeapPath;
    int Idx = -1, HeapFd = -1;
    uint64_t N = 0, HeapSize = 0;
    bool Ok = true;
    RunWriter(const std::string &D, uint64_t Seq) : Dir(D)
    {
        char Name[32]; std::snprintf(Name, sizeof Name, "%012llu.run", static_cast<unsigned long long>(Seq));
        Final = D + "/" + Name;
        IdxPath = Final + ".idx.tmp"; HeapPath = Final + ".heap.tmp";
        Idx = ::open(IdxPath.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        HeapFd = ::open(HeapPath.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        Ok = Idx >= 0 && HeapFd >= 0;
    }
    ~RunWriter() { if (Idx >= 0) ::close(Idx); if (HeapFd >= 0) ::close(HeapFd); ::unlink(IdxPath.c_str()); ::unlink(HeapPath.c_str()); }
    // (gathered a MiB at a time: an entry was two writes to the kernel, and a store of a few million entries took two
    // minutes to merge its runs: Deus Ex, 26 December)
    std::string IdxBuf, HeapBuf;
    void Out(int Fd, std::string &B) { if (!B.empty()) { Ok = Ok && WriteAll(Fd, B.data(), B.size()); B.clear(); } }
    void Add(const Key &K, bool Live, std::string_view V)
    {
        if (!Ok) return;
        Entry E{};
        std::memcpy(E.Key, K.B.data(), 33);
        E.Live = Live ? 1 : 0; E.Len = static_cast<uint32_t>(V.size()); E.Off = HeapSize;
        IdxBuf.append(reinterpret_cast<const char *>(&E), sizeof E);
        if (V.size() >= (1u << 20)) { Out(HeapFd, HeapBuf); Ok = Ok && WriteAll(HeapFd, V.data(), V.size()); }
        else HeapBuf.append(V);
        if (IdxBuf.size() >= (1u << 20)) Out(Idx, IdxBuf);
        if (HeapBuf.size() >= (1u << 20)) Out(HeapFd, HeapBuf);
        HeapSize += V.size(); ++N;
    }
    bool Finish(std::string *Error)
    {
        Out(Idx, IdxBuf); Out(HeapFd, HeapBuf);
        const uint64_t BloomBytes = ((std::max<uint64_t>(N, 1) * BloomBitsPerKey + 63) / 64) * 8;
        std::vector<unsigned char> Bloom(BloomBytes, 0);
        if (Ok && N)
        {
            void *M = ::mmap(nullptr, N * EntryBytes, PROT_READ, MAP_SHARED, Idx, 0);
            if (M == MAP_FAILED) Ok = false;
            else
            {
                const auto *E = static_cast<const Entry *>(M);
                uint64_t Bits[BloomHashes];
                for (uint64_t I = 0; I < N; ++I)
                {
                    BloomBits(E[I].Key, BloomBytes * 8, Bits);
                    for (uint64_t B : Bits) Bloom[B >> 3] = static_cast<unsigned char>(Bloom[B >> 3] | (1u << (B & 7)));
                }
                ::munmap(M, N * EntryBytes);
            }
        }
        const std::string Tmp = Final + ".tmp";
        const int Out = Ok ? ::open(Tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644) : -1;
        if (Out < 0) { if (Error) *Error = Final + ": cannot be written"; return false; }
        unsigned char Head[HeaderBytes];
        std::memcpy(Head, Magic, 8);
        const uint64_t HeapAt = HeaderBytes + BloomBytes + N * EntryBytes;
        std::memcpy(Head + 8, &N, 8); std::memcpy(Head + 16, &BloomBytes, 8); std::memcpy(Head + 24, &HeapAt, 8);
        bool W = WriteAll(Out, Head, sizeof Head) && WriteAll(Out, Bloom.data(), Bloom.size());
        auto Append = [&](int From, uint64_t Bytes) {
            off_t In = 0;
            while (W && Bytes) { const ssize_t C = ::copy_file_range(From, &In, Out, nullptr, Bytes, 0); if (C <= 0) { W = false; break; } Bytes -= static_cast<uint64_t>(C); }
        };
        Append(Idx, N * EntryBytes);
        Append(HeapFd, HeapSize);
        W = W && ::fsync(Out) == 0;
        ::close(Out);
        if (!W || ::rename(Tmp.c_str(), Final.c_str()) != 0) { ::unlink(Tmp.c_str()); if (Error) *Error = Final + ": cannot be written"; return false; }
        const int D = ::open(Dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (D >= 0) { ::fsync(D); ::close(D); }
        return true;
    }
};
} // namespace

bool Table::Flush(std::string *Error)
{
    std::map<Key, std::pair<bool, std::string>> Take;
    uint64_t Seq;
    {
        std::lock_guard<std::mutex> G(Mu);
        if (Buffer.empty()) return true;
        Take.swap(Buffer); BufferSize = 0;
        Seq = NextSeq++;
    }
    RunWriter W(Dir, Seq);
    for (const auto &[K, V] : Take) W.Add(K, V.first, V.second);
    if (!W.Finish(Error))
    {
        std::lock_guard<std::mutex> G(Mu);                  // put them back: nothing is lost
        for (auto &[K, V] : Take) Buffer.emplace(K, std::move(V));
        return false;
    }
    auto R = Run::Open(W.Final, Seq, Error);
    if (!R) return false;
    std::lock_guard<std::mutex> G(Mu);
    auto L = std::make_shared<std::vector<std::shared_ptr<const Run>>>(*Runs);
    L->insert(L->begin(), std::move(R));
    Runs = std::move(L);
    return true;
}

void Table::Scan(const std::function<bool(const Key &, bool, std::string_view)> &F, bool WithBuffer) const
{
    std::shared_ptr<const std::vector<std::shared_ptr<const Run>>> L;
    std::vector<std::pair<Key, std::pair<bool, std::string>>> Buf;
    {
        std::lock_guard<std::mutex> G(Mu);
        L = Runs;
        if (WithBuffer) Buf.assign(Buffer.begin(), Buffer.end());   // the buffer is small (BufferBytes at most)
    }
    // Cursors, newest first: the buffer, then the runs. Among equal keys the newest cursor wins.
    const size_t C = 1 + L->size();
    std::vector<uint64_t> At(C, 0);
    auto Has = [&](size_t I) { return I == 0 ? At[0] < Buf.size() : At[I] < (*L)[I - 1]->N; };
    auto KeyAt = [&](size_t I) -> const unsigned char * { return I == 0 ? Buf[At[0]].first.B.data() : (*L)[I - 1]->Entries[At[I]].Key; };
    for (;;)
    {
        size_t Best = C;
        for (size_t I = 0; I < C; ++I)
            if (Has(I) && (Best == C || std::memcmp(KeyAt(I), KeyAt(Best), 33) < 0)) Best = I;
        if (Best == C) return;
        Key K; std::memcpy(K.B.data(), KeyAt(Best), 33);
        bool Live; std::string_view V;
        if (Best == 0) { Live = Buf[At[0]].second.first; V = Buf[At[0]].second.second; }
        else { const Run &R = *(*L)[Best - 1]; Live = R.Entries[At[Best]].Live != 0; V = R.Value(At[Best]); }
        if (!F(K, Live, V)) return;
        for (size_t I = 0; I < C; ++I)
            if (Has(I) && std::memcmp(KeyAt(I), K.B.data(), 33) == 0) ++At[I];
    }
}

bool Table::Compact(std::string *Error)
{
    // The buffer becomes a run first; then the runs as they are now are merged into one. Puts made meanwhile stay in
    // the buffer, and runs flushed meanwhile stay in front of the merged one: both are newer than it.
    if (!Flush(Error)) return false;
    uint64_t Seq;
    std::shared_ptr<const std::vector<std::shared_ptr<const Run>>> Old;
    {
        std::lock_guard<std::mutex> G(Mu);
        Seq = NextSeq++;
        Old = Runs;
    }
    if (Old->size() <= 1) return true;
    RunWriter W(Dir, Seq);
    {
        // merge exactly the runs in Old (not ones flushed later), newest winning, tombstones dropped
        // (a heap over the runs' next keys, the newest run first among equal keys: a thousand runs are merged in
        // one pass, each key costing the heap's depth and not the run count)
        std::vector<uint64_t> At(Old->size(), 0);
        auto KeyAt = [&](size_t I) { return (*Old)[I]->Entries[At[I]].Key; };
        auto After = [&](size_t A, size_t B) { const int C = std::memcmp(KeyAt(A), KeyAt(B), 33); return C != 0 ? C > 0 : A > B; };
        std::priority_queue<size_t, std::vector<size_t>, decltype(After)> Heap(After);
        for (size_t I = 0; I < Old->size(); ++I) if ((*Old)[I]->N) Heap.push(I);
        Key Last;
        bool Any = false;
        while (!Heap.empty())
        {
            const size_t Best = Heap.top();
            Heap.pop();
            const Run &R = *(*Old)[Best];
            if (!Any || std::memcmp(Last.B.data(), R.Entries[At[Best]].Key, 33) != 0)
            {   // (the first of a key is its newest: the rest of it is skipped)
                std::memcpy(Last.B.data(), R.Entries[At[Best]].Key, 33);
                Any = true;
                if (R.Entries[At[Best]].Live) W.Add(Last, true, R.Value(At[Best]));
            }
            if (++At[Best] < R.N) Heap.push(Best);
        }
    }
    if (!W.Finish(Error)) return false;
    auto R = Run::Open(W.Final, Seq, Error);
    if (!R) return false;
    {
        std::lock_guard<std::mutex> G(Mu);
        auto L = std::make_shared<std::vector<std::shared_ptr<const Run>>>();
        for (const auto &X : *Runs)
            if (std::find(Old->begin(), Old->end(), X) == Old->end()) L->push_back(X);
        L->push_back(std::move(R));
        Runs = std::move(L);
    }
    for (const auto &X : *Old) ::unlink(X->Path.c_str());
    return true;
}

} // namespace Build
