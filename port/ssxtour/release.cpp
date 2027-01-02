// The ready-built release of SSX on Tour (USA, SLUS-21278). Only in the program scripts/make_release.sh makes.
//
//   SSXOnTour.exe --prepare --game=<disc image>   the setup step: checks that the image is the disc this program was translated from and
//                                                  keeps it as game\disc.iso (a second name for the same file where the drive can, else
//                                                  a copy; a .chd is unpacked). No window, no questions, "progress" lines.
//   SSXOnTour.exe <disc image>                    the same, then the game (an image dropped on the program)
//   SSXOnTour.exe [--scale 1..6 or auto] [--renderer native or pcsx2] [--graphics auto, d3d12 or d3d11] [--aspect 16:9 or 4:3] [--windowed or --fullscreen] [ps2run's own arguments]   the game
//
// Saves, keys.ini, logs and caches go to RECOMPLAUNCHER_DATA, or to the folder "data" next to the program without a launcher.
// With a program file or --disc among the arguments the program is an ordinary ps2run.
#ifdef PS2_RELEASE

#include "../../host/release.hpp"

#include "ps2/disc.hpp"
#include "ps2/disc_bundle.hpp"
#include "ps2/os.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <optional>
#include <system_error>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

void chd_unpack(const std::filesystem::path &in, const std::filesystem::path &out, void (*progress)(int percent));  // recomp/chdunpack

namespace {

namespace fs = std::filesystem;
using namespace ps2;

constexpr const char *kProgram = "SLUS_212.78";
constexpr std::size_t kProgramSize = 4472628;
constexpr std::uint64_t kProgramHash = 0xBA6542448198BF53ull;  // FNV-1a 64 of the disc's program
constexpr std::uint32_t kSectors = 2294112u;  // the size of the disc: a shorter image is cut off

// "" when the image is the disc this program was made from, else what is wrong with it.
std::string problem_with(const fs::path &image) {
    if (!disc::open(os::utf8(image))) return "This is not a PlayStation 2 disc image, or it is damaged.";
    std::string program, why;
    std::vector<std::uint8_t> elf;
    if (!disc::read_boot_elf(program, elf, why)) return "This is not a PlayStation 2 game disc, or the image is damaged (" + why + ").";
    if (program.find(kProgram) == std::string::npos) {
        std::string name = program.substr(program.find_last_of("\\/:") + 1);
        return "This is another disc (" + name.substr(0, name.find(';')) + "). The game needs SSX on Tour for the USA, SLUS-21278.";
    }
    std::uint64_t hash = 0xCBF29CE484222325ull;
    for (const std::uint8_t b : elf) hash = (hash ^ b) * 0x100000001B3ull;
    if (elf.size() != kProgramSize || hash != kProgramHash)
        return "The game on this disc is not the release this program was made from: its SLUS_212.78 is another version, or was changed.";
    if (disc::sector_count() < kSectors) return "This disc image is cut off: some of the game's files are missing. Make the image again.";
    return {};
}

// Another file (this program) in the image's place, so the image is closed and can be renamed.
void let_go() { disc::open(disc::current_executable_path()); }

void progress(double part, const char *what) {
    std::printf("progress %.3f %s\n", part, what);
    std::fflush(stdout);
}

void chd_progress(int percent) { progress(0.05 + percent * 0.009, "Unpacking the disc image"); }

#ifdef _WIN32
DWORD CALLBACK copy_progress(LARGE_INTEGER total, LARGE_INTEGER done, LARGE_INTEGER, LARGE_INTEGER, DWORD, DWORD, HANDLE, HANDLE, LPVOID last) {
    const int percent = total.QuadPart ? static_cast<int>(done.QuadPart * 100 / total.QuadPart) : 100;
    if (percent != *static_cast<int *>(last)) progress(0.05 + percent * 0.009, "Copying the disc image");
    *static_cast<int *>(last) = percent;
    return PROGRESS_CONTINUE;
}
#endif

bool copy(const fs::path &from, const fs::path &to, std::string &why) {
    std::error_code error;
    fs::create_hard_link(from, to, error);
    if (!error) return true;
    const auto size = fs::file_size(from, error);
    if (const auto space = fs::space(to.parent_path(), error); !error && space.available < size + (64u << 20)) {
        why = "There is not enough free space for a copy of the disc image (" + std::to_string(size / 1000000) + " MB).";
        return false;
    }
#ifdef _WIN32
    int last = -1;
    if (CopyFileExW(from.c_str(), to.c_str(), copy_progress, &last, nullptr, 0)) {
        SetFileAttributesW(to.c_str(), FILE_ATTRIBUTE_NORMAL);
        return true;
    }
    error = std::error_code(static_cast<int>(GetLastError()), std::system_category());
#else
    if (fs::copy_file(from, to, error)) return true;
#endif
    why = "The disc image could not be copied into the game's folder: " + error.message();
    return false;
}

std::string lower(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

struct Place {
    fs::path folder, image, part, ready;
};

int fail(const std::string &text) {
    std::printf("%s\n", text.c_str());
    std::fflush(stdout);
    return 1;
}

// The setup step. `given`: the player's image, "" when the launcher has the step run again from what it kept.
int prepare(const Place &place, const std::string &given, std::string &why) {
    const auto wrong = [&](const std::string &text) { return why = text, fail("wrong-input game " + text); };
    std::error_code error;
    progress(0, "Checking the disc image");
    std::string source;
    if (!given.empty()) {
        const fs::path from = os::path(given);
        if (!fs::is_regular_file(from, error)) return wrong("That file is not there any more: " + os::utf8(from.filename()));
        source = "disc image: " + std::to_string(fs::file_size(from, error)) + " bytes, " + std::to_string(static_cast<long long>(fs::last_write_time(from, error).time_since_epoch().count()));
    }
    std::string last;
    if (std::FILE *f = os::open(os::utf8(place.ready), "r")) {
        char line[200] = {};
        if (std::fgets(line, sizeof line, f)) last = line;
        std::fclose(f);
        last = last.substr(0, last.find('\n'));
    }
    const bool finished = !last.empty() && fs::exists(place.image, error);
    if (finished && (source.empty() || source == last) && problem_with(place.image).empty()) {
        progress(1, "Already built");
        return 0;
    }
    if (given.empty()) return wrong("The game's own copy of the disc image is gone or damaged. Pick your disc image again.");

    fs::create_directories(place.folder, error);
    if (error) return fail(why = "The game's folder cannot be written: " + error.message());
    for (const fs::path &left : {place.part, fs::path(place.part) += ".part"}) fs::remove(left, error);  // what a cancelled run left
    const fs::path from = os::path(given);
    if (lower(os::utf8(from.extension())) == ".chd") {
        try {
            chd_unpack(from, place.part, chd_progress);
        } catch (const std::exception &e) {
            return wrong(std::string("The .chd disc image could not be unpacked: ") + e.what());
        }
        if (const std::string bad = problem_with(place.part); !bad.empty()) {
            let_go();
            fs::remove(place.part, error);
            return wrong(bad);
        }
    } else {
        if (const std::string bad = problem_with(from); !bad.empty()) return wrong(bad);
        if (!fs::equivalent(from, place.image, error)) {
            if (!copy(from, place.part, why)) return fs::remove(place.part, error), fail(why);
        }
    }
    let_go();
    fs::remove(place.ready, error);  // from here on what was there before is replaced; a wrong file above leaves it alone
    if (fs::exists(place.part, error)) {
        fs::remove(place.image, error);
        fs::rename(place.part, place.image, error);
        if (error) return fail(why = "The disc image could not be put into the game's folder: " + error.message() + ". Is the game still running?");
    }
    std::FILE *f = os::open(os::utf8(place.ready), "w");  // last: a setup that was stopped never looks finished
    if (!f || std::fprintf(f, "%s\n", source.c_str()) < 0 || std::fclose(f) != 0) return fail(why = "The game's folder cannot be written.");
    progress(1, "Ready to play");
    return 0;
}

void tell(const std::string &text) {
    std::fprintf(stderr, "[release] %s\n", text.c_str());
#ifdef _WIN32
    if (os::env("RECOMPLAUNCHER").empty() && os::env("PS2_WINDOW_HIDDEN").empty())
        MessageBoxW(nullptr, os::path(text).wstring().c_str(), L"SSX on Tour", MB_OK | MB_ICONINFORMATION);
#endif
}

void set_default(const char *name, const std::string &value) {
    if (os::env(name).empty()) os::set_env(name, value);
}

}

bool ps2::release::begin(std::vector<std::string> &args, int &exit_code) {
    const fs::path home = os::path(disc::current_executable_path()).parent_path();
    Place place;
    place.folder = home / "game";
    place.image = place.folder / "disc.iso";
    place.part = place.folder / "disc.iso.part";
    place.ready = place.folder / "ready.txt";

    // 16:9 unless asked: the port sets the game's own Display option (Extras > Options > Game Settings) to Widescreen while the
    // picture is 16:9 and back to Normal while it is 4:3. The option is one word, kept twice: 0 Normal, 1 Letterbox, 2 Widescreen.
    bool setup = false, play = true, wide = true;
    std::string given, window = lower(os::env("RECOMPLAUNCHER_MODE")) == "bigpicture" ? "--fullscreen" : "--window";
    std::vector<std::string> rest;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string &a = args[i];
        const bool more = i + 1 < args.size();
        if (a == "--disc") return false;
        if (i == 1 && !a.empty() && a[0] != '-') {
            const std::string type = lower(os::utf8(os::path(a).extension()));
            if (type != ".iso" && type != ".chd") return false;
            setup = true;
            given = a;
        } else if (a == "--prepare") setup = true, play = false;
        else if (a.starts_with("--game=")) given = a.substr(7);
        else if (a == "--game" && more) given = args[++i];
        else if (a == "--scale" && more) os::set_env("PS2_SCALE", args[++i]);
        else if (a == "--renderer" && more) os::set_env("PS2_GS", args[++i]);
        else if (a == "--graphics" && more) os::set_env("PS2_GS_API", args[++i]);  // what PCSX2's renderer draws with
        else if (a == "--aspect" && more) wide = args[++i] != "4:3";
        else if (a == "--aniso" && more) os::set_env("PS2_ANISO", args[++i]);
        else if (a == "--windowed" || a == "--window") window = "--window";
        else if (a == "--fullscreen") window = a;
        else rest.push_back(a);
    }
    std::string why;
    if (setup) {
        exit_code = prepare(place, given, why);
        if (!play) return true;
        if (exit_code) return tell(why), true;
    }
    std::error_code error;
    if (!fs::exists(place.ready, error) || !fs::exists(place.image, error)) {
        tell("The game is not set up yet. In RecompLauncher press Set Up; without it, drop your disc image (.iso or .chd) onto SSXOnTour.exe.");
        exit_code = 20;
        return true;
    }
    const std::string given_data = os::env("RECOMPLAUNCHER_DATA");
    const fs::path data = given_data.empty() ? home / "data" : os::path(given_data);
    fs::create_directories(data, error);
    if (!fs::is_directory(data, error)) {
        tell("The folder for the saves cannot be made: " + os::utf8(data));
        exit_code = 1;
        return true;
    }
    // PCSX2's renderer: with the 60 FPS patch a race on the Direct3D 11 renderer made for Splashdown ran at about 52 pictures a
    // second on an RTX 5080, on PCSX2's at over 300
    set_default("PS2_GS", "pcsx2");
    set_default("PS2_SCALE", "3");
    set_default("PS2_WINDOW_TITLE", "SSX on Tour");
    // The game never offers to format a card, so a new card file starts formatted (runtime/src/iop/sio2.cpp)
    set_default("PS2_MC_FORMAT_NEW", "1");
    fs::create_directories(data / "saves", error);
    set_default("PS2_GS_CACHE", os::utf8(data / "cache" / "gs-cache"));
    set_default("PS2_VU_LIVE", os::utf8(data / "cache" / "vu1-live"));
    set_default("PS2_IOP_LIVE", os::utf8(data / "cache" / "iop-live"));
    set_default("PS2_EE_LIVE", os::utf8(data / "cache" / "ee-live"));
    args = {args[0], "--disc", os::utf8(place.image), window, "--game-dir", os::utf8(data), "--memcard", os::utf8(data / "saves" / "card.ps2"), "--patches", "built-in"};
    {
        const fs::path words = data / "cache" / "widescreen.txt";
        fs::create_directories(words.parent_path(), error);
        if (std::FILE *f = os::open(os::utf8(words), "w")) {
            std::fputs("1 005ADF80 4 2\n1 005AE588 4 2\n", f);
            std::fclose(f);
            args.push_back("--widescreen-patches");
            args.push_back(os::utf8(words));
        }
    }
    if (wide) args.push_back("--widescreen");
    args.insert(args.end(), rest.begin(), rest.end());
    return false;
}

// The game is translated with the 60 FPS patch (assets/ssxtour/60fps.pnach), so the program from the disc gets the same two bytes.
bool ps2::release::patch_program(std::vector<std::uint8_t> &elf) {
    static const struct { std::uint32_t address; std::uint8_t before, after; } kBytes[] = {{0x003132B4u, 0x01, 0x24}, {0x003132B8u, 0x20, 0x10}};
    const auto word = [&](std::size_t at) { std::uint32_t v = 0; if (at + 4 <= elf.size()) std::memcpy(&v, elf.data() + at, 4); return v; };
    const std::uint32_t headers = word(28), count = word(44) & 0xFFFFu;
    for (const auto &b : kBytes) {
        bool done = false;
        for (std::uint32_t i = 0; i < count && !done; ++i) {
            const std::size_t at = headers + std::size_t{i} * 32;
            const std::uint32_t offset = word(at + 4), start = word(at + 8), length = word(at + 16);
            if (word(at) != 1 || b.address < start || b.address >= start + length || std::uint64_t{offset} + length > elf.size()) continue;
            std::uint8_t &byte = elf[offset + (b.address - start)];
            if (byte != b.before && byte != b.after) return false;
            byte = b.after;
            done = true;
        }
        if (!done) return false;
    }
    return true;
}

#endif
