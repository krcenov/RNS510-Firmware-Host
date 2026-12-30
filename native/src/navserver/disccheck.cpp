// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
// The unit's map disc checks, in the order the unit makes them:
//
// 1. The engine's media wrapper (navicore/common/mediawrapper, TestDVD and TestHDD) reads
//    cdrom.toc with parseCdromToc (navicore/vendors/e60/version/version.cpp). The disc is a
//    navigation disc only if "Volume:" names CD_<n> with n > 0; a "Version:" line that reads
//    as %d.%d.%1d%1d%1d with a first number of 499 or less takes that back. Otherwise the
//    engine says "TestDVD: no navi DVD!", the disc's version is -1 and the HMI asks for the
//    navigation DVD. Then IsValidCustomer (0xF74012F0 in 5238) wants customer code 1: the
//    Customer: line divided by (~n >> 8) giving 97. Any other code, or none (no Customer: line,
//    one read before a valid Volume: line, or the old format, which has none), logs "invalid
//    customer" and resets the disc's record (0xF74011DC): version -1, and TestAndUseDVD says
//    "invalid MediaVersion". So that refuses the disc too.
// 2. dbaLib (navicore/common/dbalib) picks the database library: from dbal/versions.cfg the
//    entry whose major version is the firmware's own (lib/Arriba/dbal_Vxxx_yyy.out); the
//    disc's dbal/Vxxx_yyy/dbal.out when its minor is at least the firmware's, else the
//    firmware's. A line that doesn't read as V%3d_%3d, or no entry at all, stops it.
// 3. The library's db_init (libraries/dbal/db/db_init.cpp): the header of the "abc" file
//    (file id 17 in files.cfg) carries the database's compatibility version at 0x40 and its
//    version name at 0x30. major.minor of the former must equal the library's own
//    (idb_comp_lib_version, "5.0.3" in every library seen); else db_init fails, the engine
//    can't reach run level 6 (full database) and the disc isn't used either.
//
// 4. Not decoded, taken from the units: the database name at 0x30 of every map file with a
//    plain "SIEMENS" header must be the abc file's. A community disc whose eeu.mod had another
//    name than its other files was refused by the unit ("Please insert navigation DVD.") and
//    accepted with all of them the same; it passes steps 1-3 either way, so the refusal comes
//    later, while the engine brings up the full database (run level 6). The compressed files
//    ("(*$SIEMENS&^)" headers) differed on the accepted disc too, so they are only reported.
//
// The rest (DBINFO.TXT, zone.cfg, the files named in files.cfg) the engine reads without
// refusing a disc for it; they are reported for comparison.
#include "navserver/disccheck.h"

#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <set>

namespace nav {

namespace {

uint32_t le32(const uint8_t* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | (uint32_t(p[3]) << 24); }

std::string text_of(const Bytes& b) { return std::string(reinterpret_cast<const char*>(b.data), b.size); }

// The file's lines as fgets(250) gives them: each with its '\n' (the last maybe without).
std::vector<std::string> lines_of(const std::string& t, size_t max = 249) {
    std::vector<std::string> out;
    size_t k = 0;
    while (k < t.size()) {
        size_t e = t.find('\n', k);
        size_t end = e == std::string::npos ? t.size() : e + 1;
        if (end - k > max) end = k + max;
        out.push_back(t.substr(k, end - k));
        k = end;
    }
    return out;
}

std::string trim(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '\t')) s.pop_back();
    size_t b = s.find_first_not_of(" \t");
    return b == std::string::npos ? "" : s.substr(b);
}

// sscanf(" %[^\n]"): the rest of the line after leading blanks; false when empty
bool rest_of_line(const std::string& s, std::string& v) {
    size_t b = s.find_first_not_of(" \t\r\n\f\v");
    if (b == std::string::npos) return false;
    size_t e = s.find('\n', b);
    v = s.substr(b, e == std::string::npos ? std::string::npos : e - b);
    return !v.empty();
}

// sscanf("%d.%d.%1d%1d%1d"): the number of fields read
int scan_version(const char* p, int v[5]) {
    return std::sscanf(p, " %d.%d.%1d%1d%1d", &v[0], &v[1], &v[2], &v[3], &v[4]);
}

// cdrom.toc as parseCdromToc reads it
struct Toc {
    bool found = false, old_format = false;
    uint32_t flags = 0;           // 0x40000000 volume valid, 0x20000000 supplier, 0x10000000 area,
                                  // 0x08000000 customer, 0x80000000 version read
    int volume = 0, version_major = -1, customer_code = -1;
    unsigned long customer = 0, customer_raw = 0;
    std::string version_line, supplier, area, customer_version, phoneme = "Unknown";
    bool customer_seen = false, customer_skipped = false;
};

constexpr uint32_t kVolumeValid = 0x40000000, kSupplier = 0x20000000, kArea = 0x10000000,
                   kCustomer = 0x08000000, kVersion = 0x80000000;

bool scan_volume(const std::string& line, int& vol) {
    size_t p = line.find("CD_");
    return p != std::string::npos && std::sscanf(line.c_str() + p, "CD_%d", &vol) == 1;
}

// The old format (a line with "CD_" or ':' before "Content"): the first CD_<n> gives the
// volume, the first "db:" or "Version:" line the version (read from three characters before
// its first '.'), and the version's second number the supplier.
void parse_old(const std::vector<std::string>& lines, size_t from, Toc& t) {
    t.old_format = true;
    for (size_t i = from; i < lines.size(); ++i) {
        const std::string& line = lines[i];
        if (line.find("CD_") != std::string::npos) {
            int vol = 0;
            bool ok = scan_volume(line, vol);
            t.volume = vol;
            t.flags = (t.flags & ~kVolumeValid) | (ok && vol > 0 ? kVolumeValid : 0);
        }
        size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        if (line.find("db:") == std::string::npos && line.find("Version:") == std::string::npos) continue;
        size_t dot = line.find('.');
        if (dot == std::string::npos || dot < colon + 3) continue;
        int v[5];
        if (scan_version(line.c_str() + dot - 3, v) != 5) continue;
        t.version_line = trim(line);
        t.version_major = v[0];
        if (v[0] <= 499) t.flags &= ~kVolumeValid;
        t.flags |= kSupplier;
        t.supplier = v[1] == 93 ? "SENSIS" : v[1] == 96 ? "GEO SMART" : v[4] <= 4 ? "NAVTEQ" : "TELE ATLAS";
        return;
    }
}

Toc parse_toc(const Bytes& b) {
    Toc t;
    if (!b) return t;
    t.found = true;
    std::vector<std::string> lines = lines_of(text_of(b));
    bool content = false;
    for (size_t i = 0; i < lines.size(); ++i) {
        const std::string& line = lines[i];
        if (!content) {
            if (line == "Content\n") {
                content = true;
                continue;
            }
            if (line.find("CD_") != std::string::npos || line.find(':') != std::string::npos) {
                parse_old(lines, i, t);
                return t;
            }
        }
        auto key = [&](const char* k) { return line.compare(0, std::strlen(k), k) == 0; };
        if (key("Volume:")) {
            int vol = 0;
            bool ok = scan_volume(line, vol);
            t.volume = vol;
            t.flags = (t.flags & ~kVolumeValid) | (ok && vol > 0 ? kVolumeValid : 0);
            continue;
        }
        if (key("Area:")) {
            bool ok = rest_of_line(line.substr(5), t.area);
            t.flags = (t.flags & ~kArea) | (ok ? kArea : 0);
            continue;
        }
        if (key("Customer Version:")) {
            rest_of_line(line.substr(17), t.customer_version);
            continue;
        }
        if (key("Phoneme:")) {
            std::string p;
            if (rest_of_line(line.substr(8), p) && (p == "Navteq" || p == "Starec")) t.phoneme = p;
            continue;
        }
        if (key("Supplier:")) {
            bool ok = rest_of_line(line.substr(9), t.supplier);
            t.flags = (t.flags & ~kSupplier) | (ok ? kSupplier : 0);
        }
        if (key("Version:")) {
            int v[5];
            if (scan_version(line.c_str() + 8, v) != 5) continue;
            t.version_line = trim(line.substr(8));
            t.version_major = v[0];
            t.flags |= kVersion;
            if (v[0] <= 499) t.flags &= ~kVolumeValid;
            continue;
        }
        if (key("Customer:")) {
            t.customer_seen = true;
            if (!(t.flags & kVolumeValid)) {
                t.customer_skipped = true;   // read only while the disc is valid
                continue;
            }
            unsigned long c = 0;
            if (std::sscanf(line.c_str() + 9, " %lu", &c) != 1) continue;
            t.customer_raw = c;
            uint32_t divisor = static_cast<uint32_t>(~static_cast<uint32_t>(t.volume)) >> 8;
            c = divisor ? static_cast<uint32_t>(c) / divisor : 0;
            if (t.volume == 0x1614) c = 0x61;
            t.customer = c;
            if (c == 0x61) t.customer_code = 1;
            else if (c == 0x13) t.customer_code = 2;
            else if (c == 0x2d) t.customer_code = 3;
            else if (c == 0x49) t.customer_code = 0;
            if (t.customer_code >= 0) t.flags |= kCustomer;
        }
    }
    return t;
}

// A file from a folder on this computer (the firmware's library)
std::string read_file(const std::filesystem::path& p) {
    std::string out;
    FILE* f = _wfopen(p.c_str(), L"rb");
    if (!f) return out;
    char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
    fclose(f);
    return out;
}

// The library's own compatibility version: the string idb_comp_lib_version copies (a
// relocatable PowerPC ELF; the string is found through the function's relocations).
std::string lib_comp_version(const std::string& elf) {
    auto u16 = [&](size_t o) { return o + 2 <= elf.size() ? static_cast<uint32_t>((uint8_t)elf[o] << 8 | (uint8_t)elf[o + 1]) : 0u; };
    auto u32 = [&](size_t o) { return (u16(o) << 16) | u16(o + 2); };
    if (elf.size() < 0x34 || elf.compare(0, 4, "\x7f" "ELF") != 0 || elf[5] != 2) return "";
    uint32_t shoff = u32(0x20), shentsize = u16(0x2e), shnum = u16(0x30);
    struct Sec { uint32_t type, off, size, link, info; };
    std::vector<Sec> sec;
    for (uint32_t i = 0; i < shnum; ++i) {
        size_t h = shoff + i * shentsize;
        if (h + 40 > elf.size()) return "";
        sec.push_back({u32(h + 4), u32(h + 16), u32(h + 20), u32(h + 24), u32(h + 28)});
    }
    struct Sym { uint32_t name, value, size; uint16_t shndx; };
    std::vector<Sym> syms;
    uint32_t strtab = 0;
    for (const Sec& s : sec)
        if (s.type == 2 && s.link < sec.size()) {
            strtab = sec[s.link].off;
            for (uint32_t k = 0; k + 16 <= s.size; k += 16)
                syms.push_back({u32(s.off + k), u32(s.off + k + 4), u32(s.off + k + 8), static_cast<uint16_t>(u16(s.off + k + 14))});
            break;
        }
    const char* want = "idb_comp_lib_version__FPA5_c";
    for (const Sym& f : syms) {
        if (strtab + f.name >= elf.size() || std::strcmp(elf.c_str() + strtab + f.name, want) != 0) continue;
        for (const Sec& r : sec) {
            if (r.type != 4 || r.info != f.shndx) continue;
            for (uint32_t k = 0; k + 12 <= r.size; k += 12) {
                uint32_t off = u32(r.off + k), info = u32(r.off + k + 4), add = u32(r.off + k + 8);
                if (off < f.value || off >= f.value + f.size || (info & 0xff) != 4) continue;   // R_PPC_ADDR16_LO
                uint32_t si = info >> 8;
                if (si >= syms.size() || syms[si].shndx >= sec.size()) continue;
                size_t at = static_cast<size_t>(sec[syms[si].shndx].off) + syms[si].value + add;
                if (at >= elf.size()) continue;
                std::string s(elf.c_str() + at);
                int a, b, c;
                char end;
                if (std::sscanf(s.c_str(), "%d.%d.%d%c", &a, &b, &c, &end) == 3) return s;
            }
        }
    }
    return "";
}

// idb_clip_compatibility_version: "a.b.c" -> "a.b"; false without two dots
bool clip_version(std::string v, std::string& out) {
    size_t a = v.find('.');
    if (a == std::string::npos) return false;
    size_t b = v.find('.', a + 1);
    if (b == std::string::npos) return false;
    out = v.substr(0, b);
    return true;
}

std::string field16(const Bytes& b, size_t at) {
    if (b.size < at + 16) return "";
    std::string s(reinterpret_cast<const char*>(b.data + at), 16);
    return s.substr(0, s.find('\0'));
}

std::string fmt(const char* f, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(buf, sizeof buf, f, ap);
    va_end(ap);
    return buf;
}

}  // namespace

DiscCheck check_disc(Disc& disc, const std::string& firmware_lib) {
    DiscCheck r;
    auto add = [&](DiscCheck::Level l, const std::string& name, const std::string& detail) { r.items.push_back({l, name, detail}); };

    // --- 1. cdrom.toc ------------------------------------------------------------------------
    Toc t = parse_toc(disc.file("cdrom.toc"));
    if (!t.found) {
        add(DiscCheck::kFail, "cdrom.toc", "missing (\"parseCdromToc: file does not exist\", \"TestDVD: no navi DVD!\")");
    } else {
        if (t.old_format) add(DiscCheck::kInfo, "cdrom.toc", "old format (a line with \"CD_\" or ':' before \"Content\")");
        // one flag: set by a valid Volume line, cleared by a Version line of 499 or less, in
        // the order the lines come
        bool vol_ok = t.flags & kVolumeValid;
        bool version_bad = t.version_major >= 0 && t.version_major <= 499;
        if (t.volume > 0) add(DiscCheck::kPass, "Volume", fmt("CD_%d", t.volume));
        else add(DiscCheck::kFail, "Volume", "no \"Volume: CD_<n>\" with n above 0 (\"TestDVD: no navi DVD!\")");
        if (version_bad && !vol_ok)
            add(DiscCheck::kFail, "Version", fmt("\"%s\": the first number must be above 499 (\"TestDVD: no navi DVD!\")", t.version_line.c_str()));
        else if (version_bad)
            add(DiscCheck::kWarn, "Version", fmt("\"%s\" is 499 or less, but the Volume line after it counts", t.version_line.c_str()));
        else if (t.version_major >= 0)
            add(DiscCheck::kPass, "Version", t.version_line);
        else
            add(DiscCheck::kInfo, "Version", "none that reads as a.b.cde (not checked then)");
        if (vol_ok) r.volume = t.volume;
        const char* refused = " (\"invalid customer\", then \"TestAndUseDVD: invalid MediaVersion\")";
        if (!vol_ok) {
            add(DiscCheck::kInfo, "Customer", "not checked (the disc isn't valid by its Volume line)");
        } else if (t.old_format) {
            add(DiscCheck::kFail, "Customer", std::string("none in the old format: customer code 0, not 1") + refused);
        } else if (!t.customer_seen) {
            add(DiscCheck::kFail, "Customer", std::string("no \"Customer:\" line: customer code 0, not 1") + refused);
        } else if (t.customer_skipped && t.customer_code < 0) {
            add(DiscCheck::kFail, "Customer", std::string("the line comes before a valid Volume line, so it isn't read: customer code 0") + refused);
        } else if (t.customer_code == 1) {
            add(DiscCheck::kPass, "Customer", fmt("%lu / (~%d >> 8) = %lu", t.customer_raw, t.volume, t.customer));
        } else {
            add(DiscCheck::kFail, "Customer",
                fmt("%lu / (~%d >> 8) = %lu, not 97: customer code %d, not 1", t.customer_raw, t.volume, t.customer,
                    t.customer_code < 0 ? 0 : t.customer_code) + refused);
        }
        add(DiscCheck::kInfo, "Supplier", t.supplier.empty() ? "-" : t.supplier);
        add(DiscCheck::kInfo, "Area", t.area.empty() ? "-" : t.area);
        add(DiscCheck::kInfo, "Phoneme", t.phoneme);
        r.supplier = t.supplier;
        r.area = t.area;
        r.phoneme = t.phoneme;
        r.customer_version = t.customer_version;
    }

    // --- 2. the database library ------------------------------------------------------------
    int fw_major = 10, fw_minor = 5;
    std::filesystem::path fw_module;
    bool fw_known = false;
    if (!firmware_lib.empty()) {
        std::error_code ec;
        for (auto& e : std::filesystem::directory_iterator(std::filesystem::u8path(firmware_lib), ec)) {
            int a, b;
            if (std::sscanf(e.path().filename().u8string().c_str(), "dbal_V%d_%d.out", &a, &b) == 2) {
                fw_major = a;
                fw_minor = b;
                fw_module = e.path();
                fw_known = true;
            }
        }
    }
    add(DiscCheck::kInfo, "Firmware's library",
        fw_known ? fmt("V%03d_%03d", fw_major, fw_minor) : fmt("not known, V%03d_%03d assumed (firmware 6270/6276)", fw_major, fw_minor));
    std::string module_name, module;
    bool module_ok = false;
    Bytes vc = disc.file("dbal/versions.cfg");
    if (!vc) {
        module_name = fmt("firmware's V%03d_%03d", fw_major, fw_minor);
        add(DiscCheck::kInfo, "dbal/versions.cfg", "missing: the firmware's own library is used");
        module_ok = true;
        if (fw_known) module = read_file(fw_module);
    } else {
        int count = 0, ch_major = -1, ch_minor = -1;
        bool bad = false;
        std::string listed;
        for (const std::string& line : lines_of(text_of(vc), 32)) {
            int a, b;
            if (std::sscanf(line.c_str(), "V%3d_%3d", &a, &b) != 2) {
                add(DiscCheck::kFail, "dbal/versions.cfg", fmt("\"%s\" doesn't read as Vxxx_yyy (\"could not sscanf\")", trim(line).c_str()));
                bad = true;
                break;
            }
            ++count;
            listed += fmt("%sV%03d_%03d", listed.empty() ? "" : " ", a, b);
            if (a == fw_major) {
                ch_major = a;
                ch_minor = b;
            }
        }
        if (!bad && count == 0) add(DiscCheck::kFail, "dbal/versions.cfg", "no entries (\"FATAL!!! No matching dbal.out version on DVD!!!\")");
        if (!bad && count > 0) {
            add(DiscCheck::kPass, "dbal/versions.cfg", listed);
            if (ch_major < fw_major || (ch_major == fw_major && ch_minor < fw_minor)) {
                module_name = fmt("firmware's V%03d_%03d", fw_major, fw_minor);
                module_ok = true;
                if (fw_known) module = read_file(fw_module);
            } else {
                module_name = fmt("disc's V%03d_%03d", ch_major, ch_minor);
                Bytes m = disc.file(fmt("dbal/V%03d_%03d/dbal.out", ch_major, ch_minor));
                if (m) {
                    module_ok = true;
                    module = text_of(m);
                } else {
                    add(DiscCheck::kFail, "Library", fmt("dbal/V%03d_%03d/dbal.out is missing", ch_major, ch_minor));
                }
            }
        }
    }
    std::string lib_version;
    if (module_ok) {
        lib_version = lib_comp_version(module);
        if (lib_version.empty()) lib_version = "5.0.3";   // every library seen (V006_047 to V010_015)
        add(DiscCheck::kPass, "Library", fmt("%s, database version %s", module_name.c_str(), lib_version.c_str()));
        r.dbal = module_name;
    }

    // --- 3. db_init: the database's version against the library's --------------------------
    Bytes files_cfg = disc.file("files.cfg");
    std::string subdir = "db", body = "eeu";
    std::map<int, std::string> files;   // file id -> disc path
    if (!files_cfg) {
        add(DiscCheck::kFail, "files.cfg", "missing");
    } else {
        for (const std::string& raw : lines_of(text_of(files_cfg), 1 << 20)) {
            std::string line = raw.substr(0, raw.find('#'));
            size_t eq = line.find('=');
            if (eq == std::string::npos) continue;
            std::string k = trim(line.substr(0, eq)), v = trim(line.substr(eq + 1));
            if (k == "subdir") subdir = v;
            else if (k == "fileNameBody") body = v;
            else if (!k.empty() && std::isdigit(static_cast<unsigned char>(k[0]))) {
                char ext[16] = {};
                int comp = 0;
                if (std::sscanf(v.c_str(), "%15[^, ] , %d", ext, &comp) == 2)
                    files[std::atoi(k.c_str())] = subdir + "/" + body + (comp ? "z" : "") + "." + ext;
            }
        }
        std::string missing;
        int present = 0;
        for (auto& f : files) {
            if (disc.file(f.second)) ++present;
            else missing += (missing.empty() ? "" : ", ") + f.second;
        }
        if (missing.empty()) add(DiscCheck::kPass, "files.cfg", fmt("all %d files present", present));
        else add(DiscCheck::kInfo, "files.cfg", fmt("%d files present; not on the disc (released discs lack some too): ", present) + missing);
    }
    if (files.count(17)) {
        Bytes abc = disc.file(files[17]);
        if (!abc || abc.size < 0x5e) {
            add(DiscCheck::kFail, "Database version", files[17] + ": no file header (\"db_comp_version_init failed\")");
        } else {
            std::string comp = field16(abc, 0x40), name = field16(abc, 0x30), clip_db, clip_lib;
            if (!clip_version(comp, clip_db))
                add(DiscCheck::kFail, "Database version", fmt("\"%s\" in %s isn't a.b.c", comp.c_str(), files[17].c_str()));
            else if (clip_version(module_ok ? lib_version : std::string("5.0.3"), clip_lib) && clip_db != clip_lib)
                add(DiscCheck::kFail, "Database version",
                    fmt("%s (%s), the library takes %s.x%s (\"compatible EQ FALSE\")", comp.c_str(), files[17].c_str(), clip_lib.c_str(),
                        module_ok ? "" : " (every library seen)"));
            else
                add(DiscCheck::kPass, "Database version", fmt("%s (%s)", comp.c_str(), files[17].c_str()));
            add(DiscCheck::kInfo, "Database name", name);
            // the other files' headers: the plain ones must carry the abc's name (step 4 above),
            // the compressed ones are only reported
            std::string odd;
            std::set<std::string> zipped;
            int plain = 0;
            for (auto& f : files) {
                Bytes h = disc.file(f.second);
                if (!h || h.size < 0x50) continue;
                std::string magic(reinterpret_cast<const char*>(h.data), 16);
                std::string n = field16(h, 0x30);
                if (magic.compare(0, 13, "(*$SIEMENS&^)") == 0) {
                    if (n.compare(0, 3, name.substr(0, 3)) == 0 && n != name) zipped.insert(n);   // the feature file has other fields there
                } else if (magic.compare(0, 7, "SIEMENS") == 0) {
                    ++plain;
                    if (n != name) odd += (odd.empty() ? "" : ", ") + f.second + " " + n;
                }
            }
            if (!odd.empty())
                add(DiscCheck::kFail, "File headers",
                    "not the abc file's database name " + name + ": " + odd +
                    " (the unit refused a disc like this; inferred from the units, not decoded)");
            else if (plain)
                add(DiscCheck::kPass, "File headers", fmt("all %d plain headers name %s", plain, name.c_str()));
            if (!zipped.empty()) {
                std::string all;
                for (auto& n : zipped) all += (all.empty() ? "" : ", ") + n;
                add(DiscCheck::kWarn, "File headers", "compressed files name " + all + " (not refused: the unit accepted a disc like this)");
            }
        }
    }

    // --- the compressed ("zip") files' headers ------------------------------------------------
    // The library (flatcompressedfile.cpp) refuses a header whose biggestBlockSize, the largest
    // compressed block (u32 at 12, after "zip", the version byte, the block size and the original
    // size), is 0: "ZipFileheader of file N contains invalid data", the file doesn't open,
    // db_init fails and the disc is dropped at run level 6 (a community disc on a real unit).
    {
        std::string bad, small;
        int checked = 0;
        for (auto& f : files) {
            Bytes h = disc.file(f.second);
            if (!h || h.size < 16 || std::memcmp(h.data, "zip", 3) != 0) continue;
            ++checked;
            uint32_t block = static_cast<uint32_t>(le32(h.data + 4)), total = static_cast<uint32_t>(le32(h.data + 8));
            uint32_t biggest = static_cast<uint32_t>(le32(h.data + 12));
            uint64_t n = block ? (uint64_t(total) + block - 1) / block : 0;
            uint32_t largest = 0;
            if (16 + 4 * (n + 1) <= h.size)
                for (uint64_t i = 0; i < n; ++i)
                    largest = std::max<uint32_t>(largest, static_cast<uint32_t>(le32(h.data + 16 + 4 * (i + 1)) - le32(h.data + 16 + 4 * i)));
            if (biggest == 0) bad += (bad.empty() ? "" : ", ") + fmt("%s (file %d)", f.second.c_str(), f.first);
            else if (biggest < largest) small += (small.empty() ? "" : ", ") + fmt("%s (%u, largest block %u)", f.second.c_str(), biggest, largest);
        }
        if (!bad.empty())
            add(DiscCheck::kFail, "Compressed files", "biggestBlockSize 0 in " + bad + " (\"ZipFileheader ... contains invalid data\", db_init fails)");
        if (!small.empty())
            add(DiscCheck::kFail, "Compressed files", "biggestBlockSize below the largest block in " + small);
        if (bad.empty() && small.empty() && checked)
            add(DiscCheck::kPass, "Compressed files", fmt("all %d headers give their largest block", checked));
    }

    // --- the rest, for comparison -------------------------------------------------------------
    Bytes zone = disc.file(subdir + "/zone.cfg");
    if (zone) {
        char zn[32] = {}, zv[64] = {}, flags[32] = {};
        unsigned long zver = 0;
        if (std::sscanf(text_of(zone).c_str(), "%31s = %63s %31s %lu", zn, zv, flags, &zver) == 4) {
            unsigned long dvd = zver % 100000;
            if (r.volume > 0 && static_cast<long>(dvd) != r.volume)
                add(DiscCheck::kWarn, "zone.cfg", fmt("zone %s, disc number %lu, but the disc is CD_%d", zn, dvd, r.volume));
            else
                add(DiscCheck::kInfo, "zone.cfg", fmt("zone %s, disc number %lu", zn, dvd));
        }
    } else {
        add(DiscCheck::kWarn, "zone.cfg", "missing");
    }
    Bytes dbinfo = disc.file("DBINFO.TXT");
    if (!dbinfo) {
        add(DiscCheck::kWarn, "DBINFO.TXT", "missing (the unit shows no part number)");
    } else {
        std::string number;
        for (const std::string& line : lines_of(text_of(dbinfo), 1 << 20))
            if (line.compare(0, 16, "VersionNumber_VW") == 0) number = trim(line.substr(16));
        if (r.volume > 0 && !number.empty() && std::atoi(number.c_str()) != r.volume)
            add(DiscCheck::kWarn, "DBINFO.TXT", fmt("VersionNumber_VW %s, but the disc is CD_%d", number.c_str(), r.volume));
        else
            add(DiscCheck::kInfo, "DBINFO.TXT", "VersionNumber_VW " + (number.empty() ? std::string("-") : number));
    }

    r.accepted = true;
    for (auto& i : r.items)
        if (i.level == DiscCheck::kFail) r.accepted = false;
    return r;
}

std::string DiscCheck::report() const {
    static const char* tag[] = {"PASS", "FAIL", "WARN", "INFO"};
    std::string out;
    for (const Item& i : items) out += std::string(tag[i.level]) + "  " + i.name + ": " + i.detail + "\n";
    out += accepted ? "the unit would use this disc\n"
                    : "the unit would refuse this disc (\"Please insert navigation DVD.\")\n";
    return out;
}

}  // namespace nav
