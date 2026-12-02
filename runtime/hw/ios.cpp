#include "ios.h"

#include <cstdio>
#include <deque>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "disc_files.h"

namespace ios {
namespace {

namespace fs = std::filesystem;

uint8_t* g_mem1 = nullptr;
uint8_t* g_mem2 = nullptr;
fsys::DiscFiles g_disc;
bool g_disc_ok = false;
fs::path g_game, g_nand;
std::string g_game_id = "XXXX";

constexpr int32_t kOk = 0, kNoEntry = -6;                     // IPC errors
constexpr int32_t kFsExists = -105, kFsNoEntry = -106;        // ISFS errors
constexpr int32_t kDiOk = 1;

// Guest memory by physical (or cached/uncached virtual) address.
uint8_t* mem(uint32_t addr, uint32_t len) {
    uint32_t a = addr & 0x3FFFFFFF;
    if (a + uint64_t(len) <= (24u << 20)) return g_mem1 + a;
    if (a >= 0x10000000 && a - 0x10000000 + uint64_t(len) <= (64u << 20)) return g_mem2 + (a - 0x10000000);
    return nullptr;
}
uint32_t rd32(uint32_t addr) {
    uint8_t* p = mem(addr, 4);
    return p ? uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3] : 0;
}
void wr32(uint32_t addr, uint32_t v) {
    if (uint8_t* p = mem(addr, 4)) p[0] = uint8_t(v >> 24), p[1] = uint8_t(v >> 16), p[2] = uint8_t(v >> 8), p[3] = uint8_t(v);
}
void wr64(uint32_t addr, uint64_t v) { wr32(addr, uint32_t(v >> 32)), wr32(addr + 4, uint32_t(v)); }
std::string rdstr(uint32_t addr, uint32_t max) {
    std::string s;
    uint8_t* p = mem(addr, 1);
    for (uint32_t i = 0; p && i < max && mem(addr + i, 1) && p[i]; ++i) s += char(p[i]);
    return s;
}
void fill(uint32_t addr, uint32_t len, uint8_t v) {
    if (uint8_t* p = mem(addr, len)) std::memset(p, v, len);
}

struct Buf {
    uint32_t addr, len;
};

std::deque<uint32_t> g_completed;  // requests answered after they were left pending
void finish_later(uint32_t req, int32_t result) {
    uint32_t cmd = rd32(req);
    wr32(req + 4, uint32_t(result));
    wr32(req + 8, cmd);
    wr32(req, 8);
    g_completed.push_back(req);
}
uint32_t g_current_req = 0;  // the request being executed (for devices that answer later)

// One log line per (device, command) the first few times, so new requests stand out.
void log_once(const std::string& dev, const char* kind, uint32_t cmd, int32_t result) {
    static std::map<std::string, int> seen;
    char key[160];
    std::snprintf(key, sizeof key, "%s %s %X", dev.c_str(), kind, cmd);
    if (seen[key]++ < 3) std::fprintf(stderr, "[ios] %s -> %d\n", key, result);
}

uint64_t title_id() {
    uint32_t lo = 0;
    for (int i = 0; i < 4; ++i) lo = lo << 8 | uint8_t(g_game_id[i]);
    return 0x0001000000000000ull | lo;
}

// --- Devices ------------------------------------------------------------------
// A result of std::nullopt means "no reply": the request stays pending.
using Result = std::optional<int32_t>;

struct Handle {
    virtual ~Handle() = default;
    virtual std::string name() const = 0;
    virtual Result ioctl(uint32_t cmd, Buf in, Buf out) {
        log_once(name(), "ioctl", cmd, kOk);
        return kOk;
    }
    virtual Result ioctlv(uint32_t cmd, const std::vector<Buf>& in, const std::vector<Buf>& io) {
        log_once(name(), "ioctlv", cmd, kOk);
        return kOk;
    }
    virtual Result read(Buf) { return -4; }
    virtual Result write(Buf) { return -4; }
    virtual Result seek(int32_t, int32_t) { return -4; }
};

struct Di : Handle {
    std::string name() const override { return "/dev/di"; }
    Result ioctl(uint32_t cmd, Buf in, Buf out) override {
        int32_t r = kDiOk;
        switch (cmd) {
        case 0x12:  // Inquiry: drive revision and date
            fill(out.addr, out.len, 0);
            wr32(out.addr, 0x00000002);
            wr32(out.addr + 4, 0x20060526);
            break;
        case 0x70:  // ReadDiscID: the first 0x20 bytes of the disc header
            if (uint8_t* p = mem(out.addr, 0x20); p && g_disc_ok) std::memcpy(p, g_disc.header().data(), 0x20);
            break;
        case 0x71:    // Read from the game partition
        case 0x8D: {  // Unencrypted read from the raw disc: only the header is the same
            uint32_t len = std::min(rd32(in.addr + 4), out.len);
            uint64_t off = uint64_t(rd32(in.addr + 8)) << 2;
            uint8_t* p = mem(out.addr, len);
            if (!p) return 2;
            bool found = g_disc_ok && (cmd == 0x71 || off < 0x440) && g_disc.read(off, len, p);
            if (cmd == 0x8D && off >= 0x440) std::memset(p, 0, len);
            static int logged = 0;
            if (logged++ < 40)
                std::fprintf(stderr, "[ios] /dev/di read%s %08llX +%X%s\n", cmd == 0x8D ? " (raw)" : "",
                             (unsigned long long)off, len, found ? "" : " (nothing there)");
            break;
        }
        case 0x88:  // GetCoverStatus: disc inserted
            fill(out.addr, out.len, 0);
            wr32(out.addr, 2);
            break;
        case 0x7A: case 0x95: case 0xE0:  // cover register, status register, last error: all clear
            fill(out.addr, out.len, 0);
            break;
        default: break;  // reset, seek, stop motor, audio config, cover interrupt ack: nothing to do
        }
        log_once(name(), "ioctl", cmd, r);
        return r;
    }
    Result ioctlv(uint32_t cmd, const std::vector<Buf>& in, const std::vector<Buf>& io) override {
        if (cmd == 0x8B) {  // OpenPartition: hand back the TMD if the extractor saved one
            std::vector<Buf> all = in;
            all.insert(all.end(), io.begin(), io.end());
            if (all.size() > 3) {
                fill(all[3].addr, all[3].len, 0);
                std::ifstream f(g_game / "tmd.bin", std::ios::binary);
                if (f && mem(all[3].addr, all[3].len)) f.read(reinterpret_cast<char*>(mem(all[3].addr, all[3].len)), all[3].len);
            }
            if (all.size() > 4) wr32(all[4].addr, 0);
        }
        log_once(name(), "ioctlv", cmd, kDiOk);
        return kDiOk;
    }
};

struct Es : Handle {
    std::string name() const override { return "/dev/es"; }
    Result ioctlv(uint32_t cmd, const std::vector<Buf>& in, const std::vector<Buf>& io) override {
        auto out = [&](size_t i) { return i < io.size() ? io[i] : Buf{0, 0}; };
        switch (cmd) {
        case 0x20: wr64(out(0).addr, title_id()); break;  // GetTitleID
        case 0x07: wr32(out(0).addr, 0x0BADC0DE); break;  // GetDeviceID
        case 0x1D: {                                     // GetTitleDir
            char dir[32];
            uint64_t t = in.empty() ? title_id() : (uint64_t(rd32(in[0].addr)) << 32 | rd32(in[0].addr + 4));
            std::snprintf(dir, sizeof dir, "/title/%08x/%08x/data", uint32_t(t >> 32), uint32_t(t));
            fill(out(0).addr, out(0).len, 0);
            if (uint8_t* p = mem(out(0).addr, out(0).len)) std::memcpy(p, dir, std::min<size_t>(strlen(dir), out(0).len));
            break;
        }
        case 0x0C: case 0x0E: case 0x12: wr32(out(0).addr, 1); break;  // title / ticket view counts
        case 0x16: if (io.size() > 1) wr32(io[1].addr, 0); break;        // GetConsumption: no limits
        default:
            for (const Buf& b : io) fill(b.addr, b.len, 0);
            break;
        }
        log_once(name(), "ioctlv", cmd, kOk);
        return kOk;
    }
};

struct Stm : Handle {
    std::string path;
    explicit Stm(std::string p) : path(std::move(p)) {}
    std::string name() const override { return path; }
    Result ioctl(uint32_t cmd, Buf in, Buf out) override {
        // The event hook only answers when the power or reset button is pressed.
        if (path == "/dev/stm/eventhook" && cmd == 0x1000) {
            log_once(name(), "ioctl (held)", cmd, 0);
            return std::nullopt;
        }
        return Handle::ioctl(cmd, in, out);
    }
};

// Internal storage paths map to files under the NAND folder.
fs::path host_path(const std::string& nand_path) {
    std::string rel = nand_path;
    while (!rel.empty() && rel[0] == '/') rel.erase(0, 1);
    if (rel.find("..") != std::string::npos) return {};
    return g_nand / fs::path(rel);
}

struct NandFile : Handle {
    std::string path;
    std::fstream f;
    uint32_t pos = 0;
    std::string name() const override { return path; }
    uint32_t size() {
        std::error_code ec;
        auto s = fs::file_size(host_path(path), ec);
        return ec ? 0 : uint32_t(s);
    }
    Result read(Buf b) override {
        uint8_t* p = mem(b.addr, b.len);
        if (!p) return -4;
        f.clear();
        f.seekg(pos);
        f.read(reinterpret_cast<char*>(p), b.len);
        uint32_t n = uint32_t(f.gcount());
        pos += n;
        return int32_t(n);
    }
    Result write(Buf b) override {
        uint8_t* p = mem(b.addr, b.len);
        if (!p) return -4;
        f.clear();
        f.seekp(pos);
        f.write(reinterpret_cast<char*>(p), b.len);
        f.flush();
        pos += b.len;
        return int32_t(b.len);
    }
    Result seek(int32_t where, int32_t whence) override {
        int64_t base = whence == 0 ? 0 : whence == 1 ? pos : size();
        int64_t np = base + where;
        if (np < 0 || np > size()) return -101;
        pos = uint32_t(np);
        return int32_t(pos);
    }
    Result ioctl(uint32_t cmd, Buf in, Buf out) override {
        if (cmd == 0x0B) {  // GetFileStats: size and position
            wr32(out.addr, size());
            wr32(out.addr + 4, pos);
            return kOk;
        }
        return Handle::ioctl(cmd, in, out);
    }
};

struct FsDev : Handle {
    std::string name() const override { return "/dev/fs"; }
    Result ioctl(uint32_t cmd, Buf in, Buf out) override {
        int32_t r = kOk;
        std::error_code ec;
        switch (cmd) {
        case 0x02:  // GetStats
            fill(out.addr, out.len, 0);
            wr32(out.addr, 0x4000);       // cluster size
            wr32(out.addr + 4, 0x4000);   // free clusters
            wr32(out.addr + 0x10, 0x8000);  // free inodes
            break;
        case 0x03: case 0x09: {  // CreateDir / CreateFile: path at offset 6
            fs::path p = host_path(rdstr(in.addr + 6, 64));
            if (p.empty()) { r = -101; break; }
            if (fs::exists(p, ec)) { r = kFsExists; break; }
            fs::create_directories(p.parent_path(), ec);
            if (cmd == 0x03) fs::create_directory(p, ec);
            else std::ofstream(p, std::ios::binary);
            break;
        }
        case 0x06: {  // GetAttr: owner, group, path, permissions
            std::string np = rdstr(in.addr, 64);
            if (!fs::exists(host_path(np), ec)) { r = kFsNoEntry; break; }
            fill(out.addr, out.len, 0);
            wr32(out.addr, 0x1000);
            if (uint8_t* p = mem(out.addr + 6, 64)) std::memcpy(p, np.c_str(), std::min<size_t>(np.size(), 63));
            if (uint8_t* p = mem(out.addr + 0x46, 3)) p[0] = 3, p[1] = 3, p[2] = 3;
            break;
        }
        case 0x07: {  // Delete
            fs::path p = host_path(rdstr(in.addr, 64));
            if (!fs::exists(p, ec)) r = kFsNoEntry;
            else fs::remove_all(p, ec);
            break;
        }
        case 0x08: {  // Rename
            fs::path a = host_path(rdstr(in.addr, 64)), b = host_path(rdstr(in.addr + 64, 64));
            if (!fs::exists(a, ec)) { r = kFsNoEntry; break; }
            fs::remove_all(b, ec);
            fs::create_directories(b.parent_path(), ec);
            fs::rename(a, b, ec);
            break;
        }
        default: break;  // SetAttr, Format, Shutdown
        }
        log_once(name(), "ioctl", cmd, r);
        return r;
    }
    Result ioctlv(uint32_t cmd, const std::vector<Buf>& in, const std::vector<Buf>& io) override {
        int32_t r = kOk;
        std::error_code ec;
        fs::path p = in.empty() ? fs::path() : host_path(rdstr(in[0].addr, 64));
        if (cmd == 0x04) {  // ReadDir: names (NUL-separated) and count
            if (!fs::is_directory(p, ec)) r = kFsNoEntry;
            else {
                std::vector<std::string> names;
                for (auto& e : fs::directory_iterator(p, ec)) names.push_back(e.path().filename().string());
                if (in.size() >= 2 && io.size() >= 2) {
                    uint32_t max = rd32(in[1].addr), n = 0, at = io[0].addr;
                    fill(io[0].addr, io[0].len, 0);
                    for (auto& nm : names) {
                        if (n >= max || at + nm.size() + 1 > io[0].addr + io[0].len) break;
                        if (uint8_t* d = mem(at, uint32_t(nm.size() + 1))) std::memcpy(d, nm.c_str(), nm.size() + 1);
                        at += uint32_t(nm.size() + 1);
                        ++n;
                    }
                    wr32(io[1].addr, n);
                } else if (!io.empty()) {
                    wr32(io[0].addr, uint32_t(names.size()));
                }
            }
        } else if (cmd == 0x0C) {  // GetUsage: clusters and inodes
            uint64_t bytes = 0, inodes = 0;
            if (fs::exists(p, ec))
                for (auto& e : fs::recursive_directory_iterator(p, ec)) {
                    ++inodes;
                    if (e.is_regular_file(ec)) bytes += e.file_size(ec);
                }
            if (io.size() >= 2) wr32(io[0].addr, uint32_t((bytes + 0x3FFF) / 0x4000)), wr32(io[1].addr, uint32_t(inodes));
        }
        log_once(name(), "ioctlv", cmd, r);
        return r;
    }
};

// The Wii's Bluetooth controller, a USB device (/dev/usb/oh1/57e/305) that speaks HCI.
// For now it is a controller with no remotes nearby: HCI commands succeed and the
// game's Bluetooth stack can finish starting. Input will be fed in above this layer.
struct Bluetooth : Handle {
    std::string name() const override { return "/dev/usb/oh1/57e/305"; }
    std::deque<std::vector<uint8_t>> events;  // HCI events waiting for the game to read
    std::deque<std::pair<uint32_t, Buf>> event_reads;  // pending reads of the event endpoint

    void event(std::vector<uint8_t> e) {
        events.push_back(std::move(e));
        pump();
    }
    void pump() {
        while (!events.empty() && !event_reads.empty()) {
            auto [req, buf] = event_reads.front();
            event_reads.pop_front();
            auto& e = events.front();
            uint32_t n = std::min<uint32_t>(uint32_t(e.size()), buf.len);
            if (uint8_t* p = mem(buf.addr, n)) std::memcpy(p, e.data(), n);
            events.pop_front();
            finish_later(req, int32_t(n));
        }
    }
    void command_complete(uint16_t opcode, std::vector<uint8_t> params) {
        std::vector<uint8_t> e = {0x0E, 0, 1, uint8_t(opcode), uint8_t(opcode >> 8), 0x00};  // status: success
        e.insert(e.end(), params.begin(), params.end());
        e[1] = uint8_t(e.size() - 2);
        event(std::move(e));
    }
    void hci_command(const uint8_t* p, uint32_t len) {
        if (len < 3) return;
        uint16_t op = uint16_t(p[0] | p[1] << 8);
        log_once(name(), "hci", op, 0);
        switch (op) {
        case 0x1009: command_complete(op, {0x11, 0x22, 0x33, 0x44, 0x09, 0x00}); break;           // Read BD_ADDR
        case 0x1001: command_complete(op, {0x03, 0xA7, 0x40, 0x03, 0x0F, 0x00, 0x0E, 0x43}); break;  // Local version
        case 0x1003: command_complete(op, {0xBC, 0x02, 0x04, 0x38, 0x08, 0x00, 0x00, 0x00}); break;  // Local features
        case 0x1005: command_complete(op, {0x53, 0x01, 0x40, 0x0A, 0x00, 0x00, 0x00}); break;        // Buffer sizes
        case 0x0C12: command_complete(op, {0x00, 0x00}); break;                                    // Delete stored link key
        case 0x0C0D: command_complete(op, {0x00, 0x00, 0x00, 0x00}); break;                        // Read stored link key
        case 0x0C14: command_complete(op, std::vector<uint8_t>(248, 0)); break;                    // Read local name
        case 0x0401:  // Inquiry: accepted, then finds nothing
            event({0x0F, 4, 0x00, 1, uint8_t(op), uint8_t(op >> 8)});
            event({0x01, 1, 0x00});
            break;
        default: command_complete(op, {}); break;  // settings writes and vendor commands: success
        }
    }
    Result ioctlv(uint32_t cmd, const std::vector<Buf>& in, const std::vector<Buf>& io) override {
        if (cmd == 0 && in.size() >= 5 && !io.empty()) {  // control message: an HCI command
            uint32_t len = std::min<uint32_t>(io[0].len, 0x200);
            if (uint8_t* p = mem(io[0].addr, len)) hci_command(p, len);
            return int32_t(len);
        }
        if ((cmd == 1 || cmd == 2) && !in.empty() && !io.empty()) {  // bulk / interrupt transfer
            uint8_t* ep = mem(in[0].addr, 1);
            uint8_t endpoint = ep ? *ep : 0;
            log_once(name(), cmd == 1 ? "bulk" : "intr", endpoint, 0);
            if (endpoint == 0x81) {  // HCI events
                event_reads.push_back({g_current_req, io[0]});
                pump();
                return std::nullopt;
            }
            if (endpoint == 0x02) return int32_t(io[0].len);  // ACL data out: nobody to send to
            return std::nullopt;                             // ACL data in: nothing will arrive
        }
        return Handle::ioctlv(cmd, in, io);
    }
};

std::map<int32_t, std::unique_ptr<Handle>> g_fds;

int32_t open_path(const std::string& path, uint32_t mode) {
    std::unique_ptr<Handle> h;
    if (path == "/dev/di") h = std::make_unique<Di>();
    else if (path == "/dev/es") h = std::make_unique<Es>();
    else if (path == "/dev/fs") h = std::make_unique<FsDev>();
    else if (path.rfind("/dev/stm/", 0) == 0) h = std::make_unique<Stm>(path);
    else if (path == "/dev/usb/oh1/57e/305") h = std::make_unique<Bluetooth>();
    else if (path.rfind("/dev/", 0) == 0) return kNoEntry;
    else {
        fs::path p = host_path(path);
        std::error_code ec;
        if (p.empty() || !fs::is_regular_file(p, ec)) return kFsNoEntry;
        auto f = std::make_unique<NandFile>();
        f->path = path;
        f->f.open(p, std::ios::binary | std::ios::in | (mode & 2 ? std::ios::out : std::ios::openmode(0)));
        if (!f->f) return -102;
        h = std::move(f);
    }
    int32_t fd = 0;
    while (g_fds.count(fd)) ++fd;
    g_fds[fd] = std::move(h);
    return fd;
}

// --- Default files a console would have ------------------------------------------

// SYSCONF: "SCv0", entry count, offset table, entries, "SCed" footer, 0x4000 bytes.
std::vector<uint8_t> make_sysconf(char region) {
    struct Item {
        std::string name;
        int type;  // 1 big array, 2 small array, 3 byte, 4 short, 5 long, 7 bool
        std::vector<uint8_t> data;
    };
    auto byte = [](uint8_t v) { return std::vector<uint8_t>{v}; };
    std::vector<uint8_t> sadr(0x1008, 0);
    sadr[0] = region == 'P' ? 110 : region == 'J' ? 1 : 49;  // UK / Japan / USA
    std::vector<Item> items = {
        {"IPL.LNG", 3, byte(region == 'J' ? 0 : 1)},  // English (Japanese for Japanese discs)
        {"IPL.AR", 3, byte(1)},                        // 16:9
        {"IPL.PGS", 3, byte(1)},                       // progressive scan
        {"IPL.E60", 3, byte(1)},                       // 60 Hz
        {"IPL.SND", 3, byte(1)},                       // stereo
        {"IPL.SSV", 3, byte(0)},                       // screen burn-in reduction off
        {"IPL.DH", 3, byte(0)},
        {"IPL.EULA", 7, byte(1)},
        {"IPL.CB", 5, {0, 0, 0, 0}},
        {"IPL.IDL", 2, {0, 0}},
        {"IPL.NIK", 2, std::vector<uint8_t>(0x16, 0)},
        {"IPL.SADR", 1, sadr},
        {"BT.SENS", 5, {0, 0, 0, 3}},
        {"BT.BAR", 3, byte(0)},
        {"BT.SPKV", 3, byte(0x58)},
        {"BT.MOT", 3, byte(1)},
        {"BT.DINF", 1, std::vector<uint8_t>(0x461, 0)},
        {"BT.CDIF", 1, std::vector<uint8_t>(0x204, 0)},
    };
    std::vector<uint8_t> b(0x4000, 0);
    std::memcpy(b.data(), "SCv0", 4);
    b[4] = 0, b[5] = uint8_t(items.size());
    size_t at = 6 + 2 * (items.size() + 1);
    for (size_t i = 0; i < items.size(); ++i) {
        b[6 + 2 * i] = uint8_t(at >> 8), b[7 + 2 * i] = uint8_t(at);
        const Item& it = items[i];
        b[at++] = uint8_t(it.type << 5 | (it.name.size() - 1));
        std::memcpy(&b[at], it.name.data(), it.name.size());
        at += it.name.size();
        if (it.type == 1) b[at++] = uint8_t((it.data.size() - 1) >> 8), b[at++] = uint8_t(it.data.size() - 1);
        if (it.type == 2) b[at++] = uint8_t(it.data.size() - 1);
        std::memcpy(&b[at], it.data.data(), it.data.size());
        at += it.data.size();
        if (it.type <= 2) b[at++] = 0;
    }
    size_t end = 6 + 2 * items.size();
    b[end] = uint8_t(at >> 8), b[end + 1] = uint8_t(at);
    std::memcpy(&b[0x3FFC], "SCed", 4);
    return b;
}

// setting.txt: region settings, lightly scrambled with a rolling XOR key.
std::vector<uint8_t> make_setting_txt(char region) {
    std::string s = region == 'P'   ? "AREA=EUR\r\nMODEL=RVL-001(EUR)\r\nDVD=0\r\nMPCH=0x7FFE\r\nCODE=LEH\r\nSERNO=000000000\r\nVIDEO=PAL\r\nGAME=EU\r\n"
                    : region == 'J' ? "AREA=JPN\r\nMODEL=RVL-001(JPN)\r\nDVD=0\r\nMPCH=0x7FFE\r\nCODE=LJM\r\nSERNO=000000000\r\nVIDEO=NTSC\r\nGAME=JP\r\n"
                                    : "AREA=USA\r\nMODEL=RVL-001(USA)\r\nDVD=0\r\nMPCH=0x7FFE\r\nCODE=LU\r\nSERNO=000000000\r\nVIDEO=NTSC\r\nGAME=US\r\n";
    std::vector<uint8_t> b(0x100, 0);
    std::memcpy(b.data(), s.data(), std::min<size_t>(s.size(), b.size()));
    uint32_t key = 0x73B5DBFA;
    for (auto& c : b) {
        c ^= uint8_t(key);
        key = (key << 1) | (key >> 31);
    }
    return b;
}

void ensure_file(const std::string& nand_path, const std::vector<uint8_t>& data) {
    fs::path p = host_path(nand_path);
    std::error_code ec;
    if (fs::exists(p, ec)) return;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream(p, std::ios::binary).write(reinterpret_cast<const char*>(data.data()), std::streamsize(data.size()));
    std::fprintf(stderr, "[ios] created default %s\n", nand_path.c_str());
}

}  // namespace

bool init(uint8_t* mem1, uint8_t* mem2, const fs::path& game, const fs::path& nand) {
    g_mem1 = mem1, g_mem2 = mem2, g_game = game, g_nand = nand;
    std::string err;
    g_disc_ok = g_disc.open(game, err);
    if (!g_disc_ok) {
        std::fprintf(stderr, "[ios] disc files: %s\n", err.c_str());
        return false;
    }
    g_game_id.assign(reinterpret_cast<const char*>(g_disc.header().data()), 4);
    std::error_code ec;
    fs::create_directories(nand, ec);
    char region = g_game_id[3];
    ensure_file("/shared2/sys/SYSCONF", make_sysconf(region));
    ensure_file("/title/00000001/00000002/data/setting.txt", make_setting_txt(region));
    char data_dir[64];
    std::snprintf(data_dir, sizeof data_dir, "title/%08x/%08x/data", uint32_t(title_id() >> 32), uint32_t(title_id()));
    fs::create_directories(nand / data_dir, ec);
    std::fprintf(stderr, "[ios] disc %s: %zu files; NAND folder %s\n", g_game_id.c_str(), g_disc.file_count(),
                 nand.string().c_str());
    return true;
}

void take_completed(std::vector<uint32_t>& out) {
    out.assign(g_completed.begin(), g_completed.end());
    g_completed.clear();
}

bool execute(uint32_t req) {
    const uint32_t cmd = rd32(req), fd = rd32(req + 8);
    auto arg = [&](int i) { return rd32(req + 0x0C + 4 * i); };
    Result r = kOk;
    g_current_req = req;
    Handle* h = g_fds.count(int32_t(fd)) ? g_fds[int32_t(fd)].get() : nullptr;
    switch (cmd) {
    case 1: {  // open(path, mode)
        std::string path = rdstr(arg(0), 64);
        r = open_path(path, arg(1));
        std::fprintf(stderr, "[ios] open %s (mode %u) -> %d\n", path.c_str(), arg(1), *r);
        break;
    }
    case 2:  // close
        r = g_fds.erase(int32_t(fd)) ? kOk : -4;
        break;
    case 3: r = h ? h->read({arg(0), arg(1)}) : Result(-4); break;
    case 4: r = h ? h->write({arg(0), arg(1)}) : Result(-4); break;
    case 5: r = h ? h->seek(int32_t(arg(0)), int32_t(arg(1))) : Result(-4); break;
    case 6: r = h ? h->ioctl(arg(0), {arg(1), arg(2)}, {arg(3), arg(4)}) : Result(-4); break;
    case 7: {
        std::vector<Buf> in, io;
        uint32_t n_in = arg(1), n_io = arg(2), vec = arg(3);
        for (uint32_t i = 0; i < n_in + n_io && i < 32; ++i) {
            Buf b{rd32(vec + 8 * i), rd32(vec + 8 * i + 4)};
            (i < n_in ? in : io).push_back(b);
        }
        r = h ? h->ioctlv(arg(0), in, io) : Result(-4);
        break;
    }
    default:
        std::fprintf(stderr, "[ios] unknown request type %u\n", cmd);
        r = -4;
        break;
    }
    if (!r) return false;
    wr32(req + 4, uint32_t(*r));
    wr32(req + 8, cmd);  // the reply carries the original command where the fd was
    wr32(req, 8);        // 8 = reply
    return true;
}

}  // namespace ios
