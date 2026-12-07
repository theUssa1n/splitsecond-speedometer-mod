#include "hud_speed.h"

#include <windows.h>

#include <cctype>
#include <cmath>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <utility>
#include <vector>
#include <fstream>
#include <string>
#include <vector>

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4996)  // fopen / strcpy deprecation
#endif

#include "minhook/MinHook.h"

namespace {

// ---------------------------------------------------------
// PER-BUILD ADDRESSES
// ---------------------------------------------------------
struct BuildAddresses {
    uintptr_t nameStringVa;     // the build's own copy of "SetTargetPlayerName"
    uint32_t  elementVtable;    // Hud::cTargetPlayerElement::vftable
    uintptr_t inGameUiPtr;      // global: pointer to the in-game UI object
    uintptr_t vehicleArrayPtr;  // global: pointer to the array of cars
    uintptr_t sectionParamsFn;  // sub_7CDD20 (HUD section params reader)
    uintptr_t positionQueueFn;  // sub_4DE530 (GFx command queue for element pos)
    // First bytes of the two hooked functions, taken from IDA. All zero = no
    // signature recorded yet for this build (only the "is executable code"
    // check runs). Fill these in to make the hooks refuse a mismatching exe.
    uint8_t   sectionPrologue[8];
    uint8_t   positionPrologue[8];
};

constexpr BuildAddresses kRetail = {
    0x00BD1520, 0x00BD1568, 0x00D66AD0, 0x00D6A04C, 0x007CDD20,
    0x004DE530
};

// Steam: offsets shifted (.rdata +0x58), code moved independently. The section
// params function address must be located by signature (T9); until then 0 keeps
// the mod idle on steam (no detour, safe).
constexpr BuildAddresses kSteam = {
    0x00BD1578, 0x00BD15C0, 0x00D5A170, 0x00D5D6EC, 0x00000000,
    0x00000000
};

const BuildAddresses* g_build = nullptr;

// Tiny spin lock for state shared between the game's threads (the hooks) and
// the render thread. Critical sections are a few instructions long.
struct SpinLock {
    volatile LONG v = 0;
    void lock() { while (InterlockedCompareExchange(&v, 1, 0) != 0) Sleep(0); }
    void unlock() { InterlockedExchange(&v, 0); }
};
struct SpinGuard {
    SpinLock& l;
    explicit SpinGuard(SpinLock& x) : l(x) { l.lock(); }
    ~SpinGuard() { l.unlock(); }
    SpinGuard(const SpinGuard&) = delete;
    SpinGuard& operator=(const SpinGuard&) = delete;
};
SpinLock g_textLock;  // guards g_observedParamsFile and g_modeName

constexpr uintptr_t kExpectedModuleBase = 0x00400000;

constexpr uint32_t kContextOffset  = 0x00000070;
constexpr uint32_t kSetNameOffset  = 0x00000074;

const char* const kElementName      = "SetTargetPlayerName";
const char* const kSetSpeedFn       = "SetSpeed";
const char* const kSetSpeedPosFn    = "SetSpeedPositionOverride";
const char* const kSetStyleFn       = "SpeedStyle";
const char* const kHideFn           = "SpeedHide";

constexpr int kMaxInstances = 4;

constexpr uint32_t kVehicleStride = 0x00000FA8;
constexpr uint32_t kVehicleSpeed  = 0x00000F4C;

constexpr uint32_t kContextInnerOffset = 0x4;
constexpr uint32_t kInvokeVtableEntry  = 0x48 / 4;

typedef void* (__fastcall* tInvokeActionScript)(void* self, void* edx, const char* name,
                                                void* result, void* args, int argc);

struct GfxValue {
    uint32_t type;
    uint32_t pad;
    union {
        double num;
        const char* str;
    } v;
};
static_assert(sizeof(GfxValue) == 16, "GFxValue must match the engine layout");

// ---------------------------------------------------------
// STATE
// ---------------------------------------------------------
uintptr_t     g_elements[kMaxInstances] = {0};
volatile LONG g_elementCount = 0;

bool g_metric = false;

// Fixed position from speedo.ini. Same coordinate space as 'Speed Element X/Y'
// in the params (negative values are valid), so presence is tracked explicitly
// instead of with a sentinel value.
float g_posX = 0.0f;
float g_posY = 0.0f;
bool  g_hasFixedPos = false;

std::string g_observedParamsFile;  // gamemode .params observed by the CreateFileA hook

bool          g_scanStarted = false;
HANDLE        g_stopEvent = nullptr;   // signalled to stop the scanner thread
volatile LONG g_stop = 0;
volatile LONG g_wantScan = 0;          // 1 while a race is on screen

// ---------------------------------------------------------
// PARAMS-DRIVEN SPEED ELEMENT ("Speed Element X/Y/Enable")
// ---------------------------------------------------------
// There are 6 HUD sections (Bumper, Chase, Bonnet, TruckChase, Splitscreen
// Horizontal/Vertical). Our setup tool writes our own keys into each of them.
// We capture the section pointers as the game builds them (detour on
// sub_7CDD20) and read our keys from the matching .params file, keyed by the
// section's name. At runtime we pick the section whose "Enable Speed Element"
// is true and apply its X/Y via SetSpeedPositionOverride.

struct SpeedCfg {
    bool   found = false;   // section header exists in the params file (even without our keys)
    bool   valid = false;   // section was captured and keys were found
    bool   enable = false;  // 'Enable Speed Element'
    float  x = 0.5f;        // 'Speed Element X'
    float  y = 0.5f;        // 'Speed Element Y'
    std::string name;       // section name, e.g. "Bumper"
    uintptr_t ptr = 0;      // section pointer in the game
    // Active-camera signature: the section's NATIVE element coordinate pairs
    // (non-zero). Every camera section places its elements at different native
    // coordinates, so the queued position set of the running camera matches the
    // signature of the active section. Used instead of the Target coordinates.
    std::vector<std::pair<float, float>> sig;
};

constexpr int kMaxSections = 6;
SpeedCfg g_sections[kMaxSections];
int      g_sectionCount = 0;
bool     g_detourInstalled = false;

// Last mode name the detour saw (used to pick the right .params file).
std::string g_modeName;

// Set (from any thread) when the observed .params file changed; the sections are
// re-parsed on the next Update() instead of being invalidated.
volatile LONG g_reparseNeeded = 0;

// ---------------------------------------------------------
// FILE HELPERS
// ---------------------------------------------------------
// Locale-independent number parser: atof() follows the C runtime locale, which
// the game may have changed (a decimal comma would make "0.3" read as 0).
double ParseDouble(const char* s) {
    if (!s) return 0.0;
    while (*s == ' ' || *s == '\t') ++s;
    bool negative = false;
    if (*s == '-') { negative = true; ++s; } else if (*s == '+') { ++s; }

    double value = 0.0;
    bool any = false;
    while (*s >= '0' && *s <= '9') { value = value * 10.0 + (*s - '0'); ++s; any = true; }
    if (*s == '.') {
        ++s;
        double scale = 0.1;
        while (*s >= '0' && *s <= '9') { value += (*s - '0') * scale; scale *= 0.1; ++s; any = true; }
    }
    if (any && (*s == 'e' || *s == 'E')) {
        ++s;
        bool expNegative = false;
        if (*s == '-') { expNegative = true; ++s; } else if (*s == '+') { ++s; }
        int exponent = 0;
        while (*s >= '0' && *s <= '9') { exponent = exponent * 10 + (*s - '0'); ++s; if (exponent > 400) exponent = 400; }
        value *= std::pow(10.0, expNegative ? -exponent : exponent);
    }
    return negative ? -value : value;
}

std::string ModuleDir() {
    char path[MAX_PATH];
    HMODULE self = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(&ModuleDir), &self) &&
        GetModuleFileNameA(self, path, MAX_PATH)) {
        std::string p(path);
        return p.substr(0, p.find_last_of("\\/") + 1);
    }
    return std::string();
}

// The game root is one level above the mod folder when the mod sits in a
// subfolder (scripts/ or plugins/); otherwise it is the mod folder itself.
std::string GameRoot() {
    std::string dir = ModuleDir();
    if (dir.empty()) return dir;
    std::string trimmed = dir;
    while (!trimmed.empty() && (trimmed.back() == '\\' || trimmed.back() == '/'))
        trimmed.pop_back();
    const std::size_t slash = trimmed.find_last_of("\\/");
    std::string leaf = (slash == std::string::npos) ? trimmed : trimmed.substr(slash + 1);
    auto lower = [](std::string s) {
        for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
    };
    std::string l = lower(leaf);
    if (l == "scripts" || l == "plugins") {
        if (slash != std::string::npos)
            return trimmed.substr(0, slash + 1);
    }
    return dir;
}

#ifdef SPEEDO_DEBUG
void DebugLog(const char* fmt, ...) {
    char text[512];
    va_list args;
    va_start(args, fmt);
    vsnprintf(text, sizeof(text), fmt, args);
    va_end(args);
    std::ofstream file(ModuleDir() + "speedo.log", std::ios::app);
    if (file.is_open()) file << text << "\n";
}
#else
#define DebugLog(...) ((void)0)
#endif

// Always-on startup log: only the reason the mod is idle (or that it runs).
void WriteLogLine(const char* text) {
    static bool first = true;
    std::ofstream file(ModuleDir() + "speedo.log",
                       first ? std::ios::trunc : std::ios::app);
    first = false;
    if (file.is_open()) file << text << "\n";
}

// ---------------------------------------------------------
// GAMEMODE PARAMS OBSERVATION (CreateFileA hook)
// ---------------------------------------------------------
// The game opens the active gamemode's .params file when a race loads. By
// observing that open we learn exactly which mode is running, without needing a
// gamemode name from the section detour (which never receives one on this build).
typedef HANDLE(WINAPI* tCreateFileA)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES,
                                     DWORD, DWORD, HANDLE);
tCreateFileA oCreateFileA = nullptr;

static bool ContainsIgnoreCase(const std::string& s, const char* sub) {
    const size_t len = std::strlen(sub);
    if (s.size() < len) return false;
    for (size_t i = 0; i + len <= s.size(); ++i) {
        bool match = true;
        for (size_t j = 0; j < len; ++j) {
            if (std::tolower(static_cast<unsigned char>(s[i + j])) !=
                std::tolower(static_cast<unsigned char>(sub[j]))) { match = false; break; }
        }
        if (match) return true;
    }
    return false;
}

HANDLE WINAPI hkCreateFileA(LPCSTR fileName, DWORD access, DWORD share,
                            LPSECURITY_ATTRIBUTES sa, DWORD disposition,
                            DWORD flags, HANDLE tmpl) {
    // Runs on whichever thread the game opens a file on, for every file it
    // opens: reject on the cheap suffix test before allocating anything.
    if (fileName && *fileName) {
        const size_t len = std::strlen(fileName);
        static const char kSuffix[] = ".params";
        const size_t suffixLen = sizeof(kSuffix) - 1;
        bool paramsFile = len > suffixLen;
        for (size_t i = 0; paramsFile && i < suffixLen; ++i)
            if (std::tolower(static_cast<unsigned char>(fileName[len - suffixLen + i])) != kSuffix[i])
                paramsFile = false;

        if (paramsFile) {
            std::string p(fileName);
            if (ContainsIgnoreCase(p, "GameModeHUDs")) {
                // Resolve against the game's current directory right now, while
                // it is the one the game itself used for this open.
                char full[MAX_PATH];
                const DWORD n = GetFullPathNameA(fileName, MAX_PATH, full, nullptr);
                if (n > 0 && n < MAX_PATH) p.assign(full, n);
                for (auto& c : p) if (c == '/') c = '\\';

                bool changed = false;
                {
                    SpinGuard guard(g_textLock);
                    if (g_observedParamsFile != p) {
                        g_observedParamsFile = p;
                        changed = true;
                    }
                }
                if (changed) {
                    DebugLog("[speedo] observed params file = '%s'", p.c_str());
                    // The game switched gamemode: ask Update() to re-parse the
                    // captured sections from this file. We do NOT clear 'valid'
                    // here - that left ActiveSectionIndex() with no candidates
                    // (permanent -1).
                    InterlockedExchange(&g_reparseNeeded, 1);
                }
            }
        }
    }
    if (oCreateFileA)
        return oCreateFileA(fileName, access, share, sa, disposition, flags, tmpl);
    return INVALID_HANDLE_VALUE;
}

// ---------------------------------------------------------
// MEMORY HELPERS
// ---------------------------------------------------------
bool IsReadable(const void* p, size_t size) {
    if (!p) return false;
    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery(p, &mbi, sizeof(mbi)) != sizeof(mbi)) return false;
    if (mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) return false;
    if (!(mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_EXECUTE_READ |
                         PAGE_EXECUTE_WRITECOPY | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE)))
        return false;
    return reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize >=
           reinterpret_cast<uintptr_t>(p) + size;
}

bool IsExecutable(uintptr_t address) {
    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery(reinterpret_cast<LPCVOID>(address), &mbi, sizeof(mbi)) != sizeof(mbi)) return false;
    if (mbi.State != MEM_COMMIT) return false;
    return (mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                           PAGE_EXECUTE_WRITECOPY)) != 0;
}

bool ReadU32(uintptr_t address, uint32_t* out) {
    __try {
        *out = *reinterpret_cast<volatile uint32_t*>(address);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool IsWritableRegion(const MEMORY_BASIC_INFORMATION& mbi) {
    if (mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) return false;
    return (mbi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY)) != 0;
}

bool StringAt(uintptr_t address, const char* expected) {
    const std::size_t length = std::strlen(expected);
    if (!IsReadable(reinterpret_cast<const void*>(address), length + 1)) return false;
    const char* text = reinterpret_cast<const char*>(address);
    return std::memcmp(text, expected, length) == 0 && text[length] == 0;
}

// Generic element match: any HUD element (not just cTargetPlayerElement) whose
// movie context at element+0x70 is a readable pointer, and whose feature-method
// name string at element+0x74 is readable printable text. This decouples the mod
// from the specific Target-Player element type.
bool ElementMatches(uintptr_t element) {
    __try {
        // element+0x70 = movie/context pointer (must be a valid low/user pointer)
        uint32_t movie = *reinterpret_cast<volatile uint32_t*>(element + kContextOffset);
        if (movie < 0x10000) return false;
        if (!IsReadable(reinterpret_cast<const void*>(movie), 4)) return false;
        // element+0x74 = pointer to the GFX method name string
        uintptr_t namePtr = *reinterpret_cast<volatile uint32_t*>(element + kSetNameOffset);
        if (namePtr < 0x10000) return false;
        if (!IsReadable(reinterpret_cast<const void*>(namePtr), 4)) return false;
        // Accept a short printable ASCII string (a method name such as
        // "SetTargetPlayerName", "SetSpeed", ...).
        const char* s = reinterpret_cast<const char*>(namePtr);
        int n = 0;
        for (; n < 48; ++n) {
            if (s[n] == 0) break;
            if (s[n] < 0x20 || s[n] > 0x7E) return false;
        }
        return n >= 3 && n < 48;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool PlayerSpeed(int player, float* speed) {
    const uintptr_t arrayPtr = GameBuild::VehicleArrayPtr();
    if (!arrayPtr) return false;
    if (!IsReadable(reinterpret_cast<const void*>(arrayPtr), 4)) return false;
    const uintptr_t vehicles = *reinterpret_cast<volatile uint32_t*>(arrayPtr);
    if (vehicles < 0x10000) return false;
    const uintptr_t at = vehicles + static_cast<uintptr_t>(player) * kVehicleStride + kVehicleSpeed;
    if (!IsReadable(reinterpret_cast<const void*>(at), 4)) return false;
    *speed = *reinterpret_cast<volatile float*>(at);
    return true;
}

// Follows the movie wrapper -> inner object -> vtable -> Invoke slot chain.
// Returns false unless every link is readable and the target is real code.
bool ResolveInvoke(void* context, uintptr_t* innerOut, uintptr_t* fnOut) {
    const uintptr_t wrapper = reinterpret_cast<uintptr_t>(context);
    if (wrapper < 0x10000) return false;
    uint32_t inner = 0, vtable = 0, fn = 0;
    if (!ReadU32(wrapper + kContextInnerOffset, &inner) || inner < 0x10000) return false;
    if (!ReadU32(inner, &vtable) || vtable < 0x10000) return false;
    if (!ReadU32(vtable + kInvokeVtableEntry * 4, &fn) || fn < 0x10000) return false;
    if (!IsExecutable(fn)) return false;
    *innerOut = inner;
    *fnOut = fn;
    return true;
}

void* InvokeActionScript(void* context, const char* name, void* result, void* args, int argc) {
    uintptr_t inner = 0, fn = 0;
    if (!ResolveInvoke(context, &inner, &fn)) return nullptr;
    // A movie torn down between the checks above and the call must not take the
    // game with it: drop the element list so the scanner looks again.
    __try {
        return reinterpret_cast<tInvokeActionScript>(fn)(
            reinterpret_cast<void*>(inner), nullptr, name, result, args, argc);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        InterlockedExchange(&g_elementCount, 0);
        return nullptr;
    }
}

// An element is alive when it still has the expected vtable, still looks like a
// HUD element, and its movie chain still resolves. Freed memory keeps its old
// bytes for a while, so the first two alone are not enough.
bool ElementAlive(uintptr_t element) {
    const uint32_t expectedVtable = GameBuild::ElementVtable();
    uint32_t vtable = 0;
    if (!ReadU32(element, &vtable)) return false;
    if (expectedVtable && vtable != expectedVtable) return false;
    if (!ElementMatches(element)) return false;

    uint32_t context = 0;
    if (!ReadU32(element + kContextOffset, &context)) return false;
    uintptr_t inner = 0, fn = 0;
    return ResolveInvoke(reinterpret_cast<void*>(context), &inner, &fn);
}

// ---------------------------------------------------------
// PARAMS FILE PARSER (Scenario C - robust, no engine helper calls)
// ---------------------------------------------------------
// The .params files live next to the exe (dc) or inside the archive (ARK, not
// handled here yet). Format:
//   /RaceSetupHUD/Bumper:
//       'Enable Speed Element' = true;
//       'Speed Element X' = 0.3 (0.0, 1.0);
//       'Speed Element Y' = 0.9 (0.0, 1.0);
//
// The setup tool writes the same per-camera keys to every gamemode .params file,
// so we do not need the gamemode name (the detour's second argument is actually
// the section name, not a filename). We resolve a single valid params file once
// and parse the requested section header from it.
std::string g_paramsFile;   // resolved (may be empty)
std::string g_paramsMode;   // gamemode the cached file was resolved for

std::string ResolveParamsFile() {
    // Take a consistent copy: the hooks write these from the game's threads.
    std::string observed, modeName;
    {
        SpinGuard guard(g_textLock);
        observed = g_observedParamsFile;
        modeName = g_modeName;
    }

    // Authoritative source: the .params file the game itself opened for this mode.
    if (!observed.empty()) {
        if (g_paramsFile != observed) {
            g_paramsFile = observed;
            DebugLog("[speedo] params file (observed) = '%s'", g_paramsFile.c_str());
        }
        return g_paramsFile;
    }

    // Re-resolve when the gamemode changed since the last resolution.
    if (!g_paramsFile.empty() && g_paramsMode == modeName) return g_paramsFile;

    const std::string gameRoot = GameRoot();
    const std::vector<std::string> roots = {
        gameRoot + "Deferred/GameModeHUDs/",
        gameRoot + "Data/GameModeHUDs/",
    };

    // Prefer the active gamemode's own file.
    if (!modeName.empty()) {
        for (const auto& root : roots) {
            std::string candidate = root + modeName + ".params";
            std::ifstream f(candidate.c_str());
            if (f.good()) {
                g_paramsFile = candidate;
                g_paramsMode = modeName;
                DebugLog("[speedo] params file (gamemode) = '%s'", g_paramsFile.c_str());
                return g_paramsFile;
            }
        }
    }
    DebugLog("[speedo] scanning params roots under '%s'", gameRoot.c_str());
    for (const auto& root : roots) {
        std::string rootSlash = root;
        if (!rootSlash.empty() && rootSlash.back() != '/' && rootSlash.back() != '\\')
            rootSlash += '/';
        WIN32_FIND_DATAA fd;
        HANDLE h = FindFirstFileA((rootSlash + "*.params").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            std::string p = rootSlash + fd.cFileName;
            // Prefer a file that contains our keys.
            std::ifstream probe(p.c_str());
            std::string probeLine;
            while (std::getline(probe, probeLine))
                if (probeLine.find("Speed Element") != std::string::npos) {
                    FindClose(h);
                    g_paramsFile = p;
                    DebugLog("[speedo] params file = '%s'", p.c_str());
                    return g_paramsFile;
                }
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    // Fallback: first .params found.
    for (const auto& root : roots) {
        std::string rootSlash = root;
        if (!rootSlash.empty() && rootSlash.back() != '/' && rootSlash.back() != '\\')
            rootSlash += '/';
        WIN32_FIND_DATAA fd;
        HANDLE h = FindFirstFileA((rootSlash + "*.params").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            g_paramsFile = rootSlash + fd.cFileName;
            FindClose(h);
            DebugLog("[speedo] params file (fallback) = '%s'", g_paramsFile.c_str());
            return g_paramsFile;
        }
    }
    return std::string();
}

SpeedCfg ParseSectionParams(const std::string& /*modeName*/, const std::string& sectionName) {
    SpeedCfg out;
    out.name = sectionName;
    if (sectionName.empty()) return out;

    // Pending X/Y per element name, for assembling the native signature pairs.
    std::map<std::string, float> pendingX, pendingY;
    // Complete pairs, filtered once the whole section has been read (the
    // "Enable <name> Element" flags may come before or after the coordinates).
    struct SigCandidate { std::string base; float x; float y; };
    std::vector<SigCandidate> candidates;
    std::map<std::string, bool> enableFlags;  // element name -> enabled in this camera

    auto trim = [](const std::string& text) {
        const std::size_t a = text.find_first_not_of(" \t");
        if (a == std::string::npos) return std::string();
        return text.substr(a, text.find_last_not_of(" \t") - a + 1);
    };

    const std::string path = ResolveParamsFile();
    if (path.empty()) return out;

    std::ifstream f(path.c_str());
    if (!f.is_open()) return out;

    // Find the section header "/RaceSetupHUD/<sectionName>:"
    const std::string header = "/RaceSetupHUD/" + sectionName + ":";

    std::string line;
    bool inSection = false;
    while (std::getline(f, line)) {
        // strip trailing CR
        if (!line.empty() && line.back() == '\r') line.pop_back();

        if (!inSection) {
            // trim leading whitespace for the header check
            std::size_t s = line.find_first_not_of(" \t");
            if (s == std::string::npos) continue;
            if (line.compare(s, header.size(), header) == 0) { inSection = true; out.found = true; }
            continue;
        }

        // Any new section header ("/Something/Name:") ends the current one, not
        // just another /RaceSetupHUD/ one - otherwise the keys of a foreign
        // section that follows would be read as ours.
        {
            std::size_t s = line.find_first_not_of(" \t");
            if (s != std::string::npos && line[s] == '/') {
                const std::size_t e = line.find_last_not_of(" \t");
                if (e != std::string::npos && line[e] == ':') break;
            }
        }

        // Key/value:  'Key' = value;
        std::size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = line.substr(0, eq);
        std::size_t k0 = key.find('\'');
        std::size_t k1 = key.rfind('\'');
        if (k0 == std::string::npos || k1 <= k0) continue;
        key = key.substr(k0 + 1, k1 - k0 - 1);
        std::size_t t0 = key.find_first_not_of(" \t");
        std::size_t t1 = key.find_last_not_of(" \t");
        if (t0 == std::string::npos) continue;
        key = key.substr(t0, t1 - t0 + 1);

        std::string val = line.substr(eq + 1);
        std::size_t semi = val.find(';');
        if (semi != std::string::npos) val = val.substr(0, semi);
        {
            std::size_t s = val.find_first_not_of(" \t");
            if (s == std::string::npos) continue;
            val = val.substr(s);
        }
        // drop the "(min, max)" range for floats
        {
            std::size_t p = val.find('(');
            if (p != std::string::npos) val = val.substr(0, p);
        }
        {
            std::size_t s = val.find_last_not_of(" \t");
            if (s != std::string::npos) val = val.substr(0, s + 1);
        }

        if (key == "Enable Speed Element") {
            out.valid = true;
            out.enable = (val == "true" || val == "1");
        } else if (key == "Speed Element X") {
            out.valid = true;
            out.x = static_cast<float>(ParseDouble(val.c_str()));
        } else if (key == "Speed Element Y") {
            out.valid = true;
            out.y = static_cast<float>(ParseDouble(val.c_str()));
        }

        // "Enable <name> Element" = false means that element is not shown in this
        // camera, so its coordinates are not part of the camera's fingerprint.
        {
            static const char kEnable[] = "Enable ";
            static const char kElement[] = " Element";
            const std::size_t en = sizeof(kEnable) - 1;
            const std::size_t el = sizeof(kElement) - 1;
            if (key.size() > en + el && key.compare(0, en, kEnable) == 0 &&
                key.compare(key.size() - el, el, kElement) == 0)
                enableFlags[trim(key.substr(en, key.size() - en - el))] =
                    (val == "true" || val == "1");
        }

        // Native layout signature: pair every "<name> Element X/Y" into a
        // non-zero coordinate pair. These native positions differ per camera and
        // are exactly the fingerprint the active-camera detector matches against
        // (so detection no longer depends on writing Tag coordinates).
        {
            const std::string suffixX = "Element X";
            const std::string suffixY = "Element Y";
            if (key.size() > suffixX.size() &&
                key.compare(key.size() - suffixX.size(), suffixX.size(), suffixX) == 0) {
                const std::string base = key.substr(0, key.size() - suffixX.size());
                const float v = static_cast<float>(ParseDouble(val.c_str()));
                if (v != 0.0f) {
                    pendingX[base] = v;
                    auto it = pendingY.find(base);
                    if (it != pendingY.end()) { candidates.push_back({ base, v, it->second }); pendingY.erase(it); }
                }
            } else if (key.size() > suffixY.size() &&
                       key.compare(key.size() - suffixY.size(), suffixY.size(), suffixY) == 0) {
                const std::string base = key.substr(0, key.size() - suffixY.size());
                const float yv = static_cast<float>(ParseDouble(val.c_str()));
                if (yv != 0.0f) {
                    pendingY[base] = yv;
                    auto it = pendingX.find(base);
                    if (it != pendingX.end()) { candidates.push_back({ base, it->second, yv }); pendingX.erase(it); }
                }
            }
        }
    }

    // Build the fingerprint: the game's own element positions only. Our own
    // 'Speed Element' pair (the user tunes it) and elements that are disabled in
    // this camera must not take part, or their coordinates could make one
    // camera look like another.
    for (const SigCandidate& c : candidates) {
        const std::string name = trim(c.base);
        if (name == "Speed") continue;
        const auto flag = enableFlags.find(name);
        if (flag != enableFlags.end() && !flag->second) continue;
        out.sig.emplace_back(c.x, c.y);
    }
    return out;
}

// ---------------------------------------------------------
// DETOUR ON sub_7CDD20
// ---------------------------------------------------------
// Called once per section (6x) at mode load:
//   __thiscall (void* ecx = section, int arg1 = 0, const char* arg2 = modeName)
using tSectionParams = void(__thiscall*)(void* section, int arg1, const char* modeName);
tSectionParams oSectionParams = nullptr;

// Section names in the order the game builds them (verified by Frida dump:
// #0 Chase, #1 Bonnet, #2 Bumper, #3 TruckChase, #4 Splitscreen H, #5 Splitscreen V)
const char* const kSectionNames[kMaxSections] = {
    "Chase", "Bonnet", "Bumper", "TruckChase",
    "Splitscreen Horizontal", "Splitscreen Vertical"
};

void __fastcall hkSectionParams(void* section, void* /*edx*/, int arg1, const char* modeName) {
    // Call the original first so the game's own section values are set.
    if (oSectionParams)
        oSectionParams(section, arg1, modeName);

    // The third argument is either the real gamemode name or a section name.
    // Only a value that is NOT a section name is the gamemode file base.
    if (modeName && *modeName) {
        bool isSection = false;
        for (int si = 0; si < kMaxSections; ++si) {
            if (std::strcmp(modeName, kSectionNames[si]) == 0) { isSection = true; break; }
        }
        if (!isSection) {
            {
                SpinGuard guard(g_textLock);
                g_modeName = modeName;
            }
            DebugLog("[speedo] gamemode='%s'", modeName);
        }
    }

    // The sections are parsed BY NAME from the params file (Update() ->
    // ReparseAllSections()), so we no longer depend on how many times, or in which
    // order, the game calls this function. It is only a "mode (re)loaded" trigger.
    InterlockedExchange(&g_reparseNeeded, 1);
}

// ---------------------------------------------------------
// SCANNER
// ---------------------------------------------------------
bool ScanRange(uintptr_t from, uintptr_t to, uintptr_t* found, int* count, int max,
               uintptr_t* resumeAt) {
    const uint32_t vtable = GameBuild::ElementVtable();
    // volatile: read again in the __except block below.
    volatile uintptr_t a = from;
    __try {
        for (; a + 4 <= to && *count < max; a += 4) {
            // Fast pre-filter: a HUD element's first dword is a vtable pointer
            // into the module's .rdata/.text range. The Target-Player vtable is
            // used as a cheap hint; generic matches are accepted via ElementMatches.
            if (vtable) {
                if (*reinterpret_cast<volatile uint32_t*>(a) != vtable) continue;
            } else {
                // No hint given: require the first dword to be a readable pointer
                // into the module image (a vtable) before doing the full match.
                uint32_t vt = *reinterpret_cast<volatile uint32_t*>(a);
                if (vt < 0x400000 || vt >= 0x400000 + 0xD93000) continue;
            }
            // Same test the per-frame check uses, so a leftover (freed) element
            // is never taken for a live one.
            if (ElementAlive(a)) found[(*count)++] = a;
        }
        *resumeAt = to;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        const uintptr_t at = a;
        *resumeAt = (at & ~static_cast<uintptr_t>(0xFFF)) + 0x1000;
        if (*resumeAt <= from) *resumeAt = from + 0x1000;
        return false;
    }
}

int ScanAll(uintptr_t* found, int max) {
    int count = 0;

    // The highest user address depends on the exe (a large-address-aware exe on
    // 64-bit Windows can have objects above 2 GB).
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    const uintptr_t maxAddress = reinterpret_cast<uintptr_t>(info.lpMaximumApplicationAddress);

    MEMORY_BASIC_INFORMATION mbi;
    uintptr_t p = 0x10000;
    while (p < maxAddress && count < max && !g_stop) {
        if (VirtualQuery(reinterpret_cast<LPCVOID>(p), &mbi, sizeof(mbi)) != sizeof(mbi)) break;
        const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        const uintptr_t end = base + static_cast<uintptr_t>(mbi.RegionSize);
        if (IsWritableRegion(mbi) && end > base + 4) {
            uintptr_t from = (p > base) ? p : base;
            while (from + 4 <= end) {
                uintptr_t resume = from;
                if (ScanRange(from, end, found, &count, max, &resume)) break;
                from = resume;
            }
            // Large regions: give the game's threads a turn.
            if (end - base > (1u << 20)) Sleep(0);
        }
        p = end;
    }
    return count;
}

DWORD WINAPI ScanThreadProc(LPVOID) {
    // Wakes every 250 ms; scans only while a race is on screen and no element
    // is known. Leaves when the stop event is signalled.
    while (WaitForSingleObject(g_stopEvent, 250) == WAIT_TIMEOUT) {
        if (!g_wantScan || g_elementCount != 0) continue;

        uintptr_t instances[kMaxInstances];
        const int count = ScanAll(instances, kMaxInstances);
        if (count > 0) {
            for (int i = 0; i < count; ++i) {
                g_elements[i] = instances[i];
                DebugLog("[speedo] element %d @ 0x%08X", i, static_cast<unsigned>(instances[i]));
            }
            InterlockedExchange(&g_elementCount, count);
        } else {
            DebugLog("[speedo] no element in memory yet");
            if (WaitForSingleObject(g_stopEvent, 2000) != WAIT_TIMEOUT) break;
        }
    }
    return 0;
}

// ---------------------------------------------------------
// CONFIG
// ---------------------------------------------------------
std::string ConfigPath() {
    return ModuleDir() + "speedo.ini";
}

void SaveConfig() {
    std::ofstream file(ConfigPath(), std::ios::trunc);
    if (!file.is_open()) return;
    file << "; 0 = miles (MPH), 1 = kilometres (KM/H)\n"
         << "speedunit=" << (g_metric ? 1 : 0) << "\n";
    if (g_hasFixedPos)
        file << "; fixed position of the speed text, in the same units as 'Speed Element X/Y'\n"
             << "; in the .params files (negative values are fine; remove both lines to\n"
             << "; follow the params)\n"
             << "posx=" << g_posX << "\n"
             << "posy=" << g_posY << "\n";
}

void LoadConfig() {
    std::ifstream file(ConfigPath());
    if (!file.is_open()) { SaveConfig(); return; }
    bool gotX = false, gotY = false;
    std::string line;
    while (std::getline(file, line)) {
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = line.substr(0, eq);
        while (!key.empty() && (key.back() == ' ' || key.back() == '\t' || key.back() == '\r'))
            key.pop_back();
        if (key == "speedunit") {
            g_metric = (std::atoi(line.c_str() + eq + 1) != 0);
        } else if (key == "posx") {
            g_posX = static_cast<float>(ParseDouble(line.c_str() + eq + 1));
            gotX = true;
        } else if (key == "posy") {
            g_posY = static_cast<float>(ParseDouble(line.c_str() + eq + 1));
            gotY = true;
        }
    }
    g_hasFixedPos = gotX && gotY;
}

// Re-parse every captured section from the (now known) params file, keeping the
// section pointers. Called from Update() when g_reparseNeeded was raised.
void ReparseAllSections() {
    g_sectionCount = kMaxSections;
    for (int i = 0; i < kMaxSections; ++i) {
        SpeedCfg r = ParseSectionParams(std::string(), kSectionNames[i]);
        g_sections[i] = r;
        DebugLog("[speedo] parsed %d = %s found=%d valid=%d enable=%d speed=(%.3f,%.3f) sig=%zu file='%s'",
                 i, kSectionNames[i], r.found, r.valid, r.enable, r.x, r.y, r.sig.size(),
                 g_paramsFile.c_str());
    }
}

}  // namespace

// ---------------------------------------------------------
// ACTIVE-SECTION DETECTION (T6)
// ---------------------------------------------------------
// The game queues the applied position of HUD elements through sub_4DE530
// (a GFx command queue). The Target Player element receives the coordinates of
// the ACTIVE camera section. By intercepting that queue call and matching the
// coordinates against the per-section 'Target Player Element X/Y' we captured in
// the detour, we find the active section index with no additional game state.
//
// Call convention (verified):
//   int* __thiscall sub_4DE530(this /*ecx*/,
//       int* a2, int a3, int a4, int a5, int a6,
//       int a7, int a8, int a9, int a10)
//   x = low dword of the x double in a5, y = low dword of the y double in a9.
using tPositionQueue = int* (__thiscall*)(void*, int*, int, int, int, int,
                                          int, int, int, int);
tPositionQueue oPositionQueue = nullptr;

static double PairToDouble(int lo, int hi) {
    unsigned long long u = (static_cast<unsigned long long>(static_cast<unsigned>(hi)) << 32) |
                           static_cast<unsigned>(lo);
    double d;
    std::memcpy(&d, &u, sizeof(d));
    return d;
}

// The position queue is NOT called every frame - only when a layout is applied
// (race start, camera change). So the last value per 'self' is remembered in a
// table whose contents collectively reflect the currently applied camera layout.
//
// Active-camera detection is additive-only: we never write Tag/Target
// coordinates. We match the queued position set against each section's NATIVE
// signature (its own element coordinate pairs parsed from the params file).
constexpr float kSigTol = 0.02f;

struct PosEntry { uintptr_t self; float x; float y; DWORD tick; };
constexpr int kPosTableSize = 64;
PosEntry      g_posTable[kPosTableSize];
SpinLock      g_posLock;             // guards g_posTable, g_posUsed, g_lastLayoutTick
volatile LONG g_posUsed = 0;
volatile LONG g_posLogLines = 0;
DWORD        g_lastLayoutTick = 0;   // tick of the previous queued position

static void ClearPosTable() {
    InterlockedExchange(&g_posUsed, 0);
}

static void RecordPos(uintptr_t self, float x, float y) {
    const DWORD now = GetTickCount();
    const int n = g_posUsed;
    int slot = -1;
    for (int i = 0; i < n; ++i)
        if (g_posTable[i].self == self) { slot = i; break; }
    bool changed = true;
    if (slot >= 0) {
        changed = (g_posTable[slot].x != x || g_posTable[slot].y != y);
    } else if (n < kPosTableSize) {
        slot = n;
        g_posTable[slot].self = self;
        g_posTable[slot].x = x; g_posTable[slot].y = y; g_posTable[slot].tick = now;
        InterlockedExchange(&g_posUsed, n + 1);
    } else {
        // table full (stale entries of earlier races): overwrite the oldest
        slot = 0;
        for (int i = 1; i < kPosTableSize; ++i)
            if (static_cast<LONG>(g_posTable[slot].tick - g_posTable[i].tick) > 0) slot = i;
        g_posTable[slot].self = self;
    }
    g_posTable[slot].x = x; g_posTable[slot].y = y; g_posTable[slot].tick = now;
#ifdef SPEEDO_DEBUG
    if (changed && g_posLogLines < 800) {
        InterlockedIncrement(&g_posLogLines);
        DebugLog("[pos] t=%lu self=%08X (%.4f, %.4f)", static_cast<unsigned long>(now),
                 static_cast<unsigned>(self), static_cast<double>(x), static_cast<double>(y));
    }
#else
    (void)changed;
#endif
}

int* __fastcall hkPositionQueue(void* self, void* /*edx*/, int a2, int a3, int a4,
                                int a5, int a6, int a7, int a8, int a9, int a10) {
    // Forward to the original and return its result (it returns an int*).
    int* ret = nullptr;
    if (oPositionQueue)
        ret = oPositionQueue(self, reinterpret_cast<int*>(a2), a3, a4, a5, a6,
                             a7, a8, a9, a10);

    // Only position calls (two number GFxValues). Garbage from not yet initialised
    // elements (0xE0000000 / 0xC3D5B7DD ...) fails the range test below.
    if (a3 == 3 && a7 == 3) {
        const double x = PairToDouble(a5, a6);
        const double y = PairToDouble(a9, a10);
        if (x > -100.0 && x < 100.0 && y > -100.0 && y < 100.0) {
            const DWORD now = GetTickCount();
            // The hook runs on the game's thread, the reader on the render
            // thread: the table is only touched under the lock.
            SpinGuard guard(g_posLock);
            // A gap between queue calls means a new layout is being applied (race
            // start or camera change): reset the table so it reflects exactly the
            // new camera's position set.
            if (now - g_lastLayoutTick > 600) ClearPosTable();
            g_lastLayoutTick = now;
            RecordPos(reinterpret_cast<uintptr_t>(self),
                      static_cast<float>(x), static_cast<float>(y));
        }
    }
    return ret;
}

// Does (x,y) match one of the section's native signature pairs?
static bool SigMatch(const SpeedCfg& s, float x, float y) {
    for (const auto& p : s.sig)
        if (std::fabs(p.first - x) < kSigTol && std::fabs(p.second - y) < kSigTol)
            return true;
    return false;
}

// Active camera section = the section whose native signature best matches the
// currently queued element positions (the running camera's layout). Returns -1
// when the match is not conclusive.
static int ActiveSectionBySignature() {
    // Work on a snapshot so the game's thread can keep recording.
    PosEntry table[kPosTableSize];
    int n = 0;
    {
        SpinGuard guard(g_posLock);
        n = g_posUsed;
        if (n > kPosTableSize) n = kPosTableSize;
        if (n > 0) std::memcpy(table, g_posTable, sizeof(PosEntry) * static_cast<size_t>(n));
    }

    int best = -1;
    int bestScore = 0;
    int second = 0;
    for (int si = 0; si < g_sectionCount; ++si) {
        const SpeedCfg& s = g_sections[si];
        // Every camera section with a fingerprint competes - Bonnet and
        // TruckChase included even though they carry no speed keys. If one of
        // them wins, the readout is hidden for that camera instead of being
        // drawn at another camera's position.
        if (!s.found || s.sig.empty()) continue;
        int score = 0;
        for (int i = 0; i < n; ++i) {
            if (table[i].x == 0.0f && table[i].y == 0.0f) continue;
            if (SigMatch(s, table[i].x, table[i].y)) ++score;
        }
        if (score > bestScore) { second = bestScore; bestScore = score; best = si; }
        else if (score > second) second = score;
    }
    if (bestScore >= 2 && bestScore > second) return best;
    return -1;
}

// ---------------------------------------------------------
// GAME BUILD
// ---------------------------------------------------------
GameBuild::Id GameBuild::Detect() {
    static Id cached = Id::Unknown;
    static bool resolved = false;
    if (!resolved) {
        resolved = true;
        if (reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr)) == kExpectedModuleBase) {
            if (StringAt(kRetail.nameStringVa, kElementName)) {
                g_build = &kRetail;
                cached = Id::Retail;
            } else if (StringAt(kSteam.nameStringVa, kElementName)) {
                g_build = &kSteam;
                cached = Id::Steam;
            } else {
                HudSpeed::Log("idle: unknown game build (no known HUD signature)");
            }
        } else {
            HudSpeed::Log("idle: the exe is not loaded at 0x400000 (forced ASLR?)");
        }
        DebugLog("[speedo] build: %s", cached == Id::Retail ? "retail" :
                                       (cached == Id::Steam ? "steam" : "unknown"));
    }
    return cached;
}

uintptr_t GameBuild::InGameUiPtr() { return g_build ? g_build->inGameUiPtr : 0; }
uint32_t GameBuild::ElementVtable() { return g_build ? g_build->elementVtable : 0; }
uintptr_t GameBuild::VehicleArrayPtr() { return g_build ? g_build->vehicleArrayPtr : 0; }
uintptr_t GameBuild::SectionParamsFn() { return g_build ? g_build->sectionParamsFn : 0; }
uintptr_t GameBuild::PositionQueueFn() { return g_build ? g_build->positionQueueFn : 0; }

// ---------------------------------------------------------
// PUBLIC API
// ---------------------------------------------------------
void HudSpeed::Log(const char* fmt, ...) {
    char text[256];
    va_list args;
    va_start(args, fmt);
    vsnprintf(text, sizeof(text), fmt, args);
    va_end(args);
    WriteLogLine(text);
}

void HudSpeed::Init() {
    LoadConfig();
    InterlockedExchange(&g_elementCount, 0);
    if (!g_scanStarted) {
        g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (g_stopEvent) {
            HANDLE thread = CreateThread(nullptr, 0, ScanThreadProc, nullptr, 0, nullptr);
            if (thread) {
                SetThreadPriority(thread, THREAD_PRIORITY_BELOW_NORMAL);
                CloseHandle(thread);
                g_scanStarted = true;
            }
        }
    }
}

void HudSpeed::Shutdown() {
    // The event handle is deliberately left open: the scanner thread may still
    // be waiting on it for a moment after this returns.
    InterlockedExchange(&g_stop, 1);
    InterlockedExchange(&g_wantScan, 0);
    if (g_stopEvent) SetEvent(g_stopEvent);
}

// A hook target must be real code, and - when the build table carries the
// function's first bytes - must start with exactly those bytes.
static bool HookTargetOk(uintptr_t address, const uint8_t (&prologue)[8], const char* what) {
    if (!IsExecutable(address)) {
        HudSpeed::Log("idle: %s is not executable code in this exe", what);
        return false;
    }
    bool haveSignature = false;
    for (uint8_t b : prologue) if (b) haveSignature = true;
    if (haveSignature &&
        std::memcmp(reinterpret_cast<const void*>(address), prologue, sizeof(prologue)) != 0) {
        HudSpeed::Log("idle: %s does not start with the expected bytes", what);
        return false;
    }
    return true;
}

void HudSpeed::InstallDetours() {
    if (g_detourInstalled || !g_build) return;

    const uintptr_t sectionFn = GameBuild::SectionParamsFn();
    if (sectionFn) {
        if (!HookTargetOk(sectionFn, g_build->sectionPrologue, "the section params function"))
            return;
        if (MH_CreateHook(reinterpret_cast<void*>(sectionFn),
                          reinterpret_cast<void*>(&hkSectionParams),
                          reinterpret_cast<void**>(&oSectionParams)) != MH_OK)
            return;
        if (MH_EnableHook(reinterpret_cast<void*>(sectionFn)) != MH_OK) return;
        DebugLog("[speedo] detour on sub_7CDD20 installed");
    }

    const uintptr_t posFn = GameBuild::PositionQueueFn();
    if (posFn && HookTargetOk(posFn, g_build->positionPrologue, "the position queue function")) {
        if (MH_CreateHook(reinterpret_cast<void*>(posFn),
                          reinterpret_cast<void*>(&hkPositionQueue),
                          reinterpret_cast<void**>(&oPositionQueue)) == MH_OK &&
            MH_EnableHook(reinterpret_cast<void*>(posFn)) == MH_OK) {
            DebugLog("[speedo] detour on sub_4DE530 installed (T6)");
        }
    }

    // Observe which .params the game opens to learn the active gamemode.
    HMODULE k32 = GetModuleHandleA("kernel32.dll");
    if (k32) {
        void* cfAddr = reinterpret_cast<void*>(GetProcAddress(k32, "CreateFileA"));
        if (cfAddr && MH_CreateHook(cfAddr, &hkCreateFileA,
                                    reinterpret_cast<void**>(&oCreateFileA)) == MH_OK &&
            MH_EnableHook(cfAddr) == MH_OK) {
            DebugLog("[speedo] CreateFileA hook installed");
        }
    }

    g_detourInstalled = true;
}

void HudSpeed::ToggleUnit() {
    g_metric = !g_metric;
    SaveConfig();
}

void HudSpeed::Update(bool inRace) {
    static bool wasInRace = false;
    static DWORD lastStatusTick = 0;
    static DWORD lastParseTry = 0;
    static int lastLoggedSection[kMaxInstances] = {-2, -2, -2, -2};
    static int lastGoodSection[kMaxInstances]   = {-1, -1, -1, -1};
    static float lastSentX[kMaxInstances] = {1e9f, 1e9f, 1e9f, 1e9f};
    static float lastSentY[kMaxInstances] = {1e9f, 1e9f, 1e9f, 1e9f};
    static bool hiddenSent[kMaxInstances] = {false, false, false, false};

    // The scanner only looks while a race is on screen.
    InterlockedExchange(&g_wantScan, inRace ? 1 : 0);

    if (inRace && !wasInRace) {
        DebugLog("[speedo] === entered race ===");
        InterlockedExchange(&g_reparseNeeded, 1);
        // The HUD of the previous race is gone: forget its elements so the
        // scanner finds this race's instead of trusting leftover memory.
        InterlockedExchange(&g_elementCount, 0);
        for (int k = 0; k < kMaxInstances; ++k) {
            lastLoggedSection[k] = -2;
            lastGoodSection[k] = -1;
            lastSentX[k] = lastSentY[k] = 1e9f;
            hiddenSent[k] = false;
        }
    }
    wasInRace = inRace;
    if (!inRace) return;

    {
        const DWORD now = GetTickCount();
        if (InterlockedExchange(&g_reparseNeeded, 0) ||
            (g_sectionCount == 0 && now - lastParseTry > 2000)) {
            lastParseTry = now;
            ReparseAllSections();
        }
        if (now - lastStatusTick >= 10000) {
            lastStatusTick = now;
            for (int i = 0; i < g_sectionCount; ++i) {
                const SpeedCfg& c = g_sections[i];
                DebugLog("[status] sec %d %s found=%d valid=%d en=%d speed=(%.3f,%.3f) sig=%zu",
                         i, kSectionNames[i], c.found, c.valid, c.enable, c.x, c.y, c.sig.size());
            }
        }
    }

    const int count = g_elementCount;
    if (count == 0) return;

    for (int i = 0; i < count; ++i) {
        if (ElementAlive(g_elements[i])) continue;
        DebugLog("[speedo] element went stale - rescanning");
        InterlockedExchange(&g_elementCount, 0);
        return;
    }

    GfxValue result;
    std::memset(&result, 0, sizeof(result));

    // Position handling. Priority:
    //   1. explicit posx/posy in speedo.ini (always wins),
    //   2. the active camera section (T6): apply its 'Speed Element X/Y'
    //      (falling back to the last known-good section until one resolves).
    // If no valid position is known the readout is hidden - we never fall back
    // to copying the Target-Player position.
    const bool fixedPos = g_hasFixedPos;

    for (int i = 0; i < count; ++i) {
        const uintptr_t element = g_elements[i];
        uint32_t contextValue = 0;
        if (!ReadU32(element + kContextOffset, &contextValue)) continue;
        void* context = reinterpret_cast<void*>(contextValue);
        if (reinterpret_cast<uintptr_t>(context) < 0x10000) continue;

        // Active camera section (from the queued native layout signature).
        // -1 = not conclusive yet -> keep the last good one.
        int activeSection = -1;
        if (!fixedPos) {
            activeSection = ActiveSectionBySignature();
            if (activeSection >= 0) lastGoodSection[i] = activeSection;
            if (activeSection != lastLoggedSection[i]) {
                lastLoggedSection[i] = activeSection;
                if (activeSection < 0)
                    DebugLog("[speedo] element %d: active section = -1 (signature not conclusive)", i);
                else
                    DebugLog("[speedo] element %d: active section = %d (%s)",
                             i, activeSection, kSectionNames[activeSection]);
            }
        }
        const int useSection = (activeSection >= 0) ? activeSection : lastGoodSection[i];

        // Which position to apply for this element. Only a known value counts:
        // - the explicit speedo.ini override (fixedPos), or
        // - the active camera section's 'Speed Element X/Y' when present and
        //   enabled (as-is, with its own sign).
        float px = 0.0f;
        float py = 0.0f;
        bool havePos = false;
        if (fixedPos) {
            px = g_posX;
            py = g_posY;
            havePos = true;
        } else if (useSection >= 0 && useSection < g_sectionCount) {
            const SpeedCfg& s = g_sections[useSection];
            if (s.valid && s.enable) {
                px = s.x;
                py = s.y;
                havePos = true;
            }
        }

        // Never draw the readout in an unknown location: hide it (once) until a
        // valid position resolves, so a camera without a speedometer (Bonnet,
        // disabled) does not keep showing the last camera's frozen value.
        if (!havePos) {
            if (!hiddenSent[i]) {
                InvokeActionScript(context, kHideFn, &result, nullptr, 0);
                hiddenSent[i] = true;
            }
            continue;
        }
        hiddenSent[i] = false;

        if (px != lastSentX[i] || py != lastSentY[i]) {
            lastSentX[i] = px; lastSentY[i] = py;
            DebugLog("[speedo] element %d: override -> (%.4f, %.4f) from section %d (file speed X=%.4f)",
                     i, static_cast<double>(px), static_cast<double>(py), useSection,
                     useSection >= 0 ? static_cast<double>(g_sections[useSection].x) : 0.0);
        }

        // TODO(#2, awaiting decision): the element index is the order the
        // scanner found the elements in (memory address order), which is not
        // necessarily the player index. Fine for one player; see the proposal
        // for split screen.
        float speedMph = 0.0f;
        if (!PlayerSpeed(i, &speedMph)) continue;

        float value = speedMph;
        if (g_metric) value *= 1.60934f;
        if (value < 0.0f) value = -value;
        if (!std::isfinite(value)) value = 0.0f;
        if (value > 9999.0f) value = 9999.0f;

        char text[16];
        std::snprintf(text, sizeof(text), "%d", static_cast<int>(value + 0.5f));

        // Apply the position override FIRST so SetSpeed below runs with manual=1
        // already set and never copies the Target-Player position into mc_speed.
        GfxValue pos[2];
        std::memset(pos, 0, sizeof(pos));
        pos[0].type = 3;
        pos[0].v.num = px;
        pos[1].type = 3;
        pos[1].v.num = py;
        InvokeActionScript(context, kSetSpeedPosFn, &result, pos, 2);

        GfxValue args[1];
        std::memset(args, 0, sizeof(args));
        args[0].type = 4;
        args[0].v.str = text;
        InvokeActionScript(context, kSetSpeedFn, &result, args, 1);

        // Apply the distinct styling to our own clip (hidden shadow backing,
        // tinted + scaled text) so the speed readout is easily told apart from
        // the target-player element. This only touches mc_speed, never the
        // target element's mc_AIName instance.
        InvokeActionScript(context, kSetStyleFn, &result, nullptr, 0);
    }
}

#ifdef _MSC_VER
#pragma warning(pop)
#endif
