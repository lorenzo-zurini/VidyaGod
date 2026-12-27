#include "vgtest.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <exception>

// Runs every TEST() registered across the test translation units; exits non-zero if any CHECK failed.
int main()
{
    int Failed = 0;
    // (VG_TEST_ONLY: only the tests whose name holds one of its words, comma between them, for working on a few; ctest
    // sets nothing and runs them all)
    std::vector<std::string> Only;
    if (const char *E = std::getenv("VG_TEST_ONLY"))
        for (const char *A = E; *A;) { const char *Z = std::strchr(A, ','); if (!Z) Z = A + std::strlen(A); if (Z > A) Only.emplace_back(A, Z); A = *Z ? Z + 1 : Z; }
    for (const auto &T : VgTests())
    {
        if (!Only.empty() && std::none_of(Only.begin(), Only.end(), [&](const std::string &W) { return std::strstr(T.Name, W.c_str()) != nullptr; })) continue;
        const int Before = VgFailures();
        //An exception escaping a test is that test's failure, not the end of the run: one Windows-only throw used to
        //abort every test after it, unreported.
        try { T.Fn(); }
        catch (const std::exception &E) { ++VgFailures(); std::printf("    THREW %s\n", E.what()); }
        catch (...)                     { ++VgFailures(); std::printf("    THREW (not a std::exception)\n"); }
        const bool Ok = (VgFailures() == Before);
        std::printf("[%s] %s\n", Ok ? "PASS" : "FAIL", T.Name);
        if (!Ok) ++Failed;
    }
    std::printf("\n%zu test(s), %d failed, %d check failure(s)\n",
                VgTests().size(), Failed, VgFailures());
    return VgFailures() == 0 ? 0 : 1;
}
