/*
 * ADALM-Pluto backend without libiio, speaking the IIOD protocol directly.
 *
 * Used by the Android build (libiio needs libxml2 and opens USB devices by
 * itself, which an Android app cannot do). The Pluto runs iiod, which serves
 * its IIO devices over a plain text protocol, the same one libiio uses:
 *
 *   USB  the Pluto's vendor interface "IIO" carries IIOD over pairs of bulk
 *        endpoints ("pipes"), opened with two vendor control requests. Android
 *        hands us the device as a file descriptor (android_usb.hpp), libusb
 *        wraps it. Pipe 0 carries control, pipe 1 the RX stream, pipe 2 (when
 *        present) the TX stream, so tuning never waits behind a sample buffer.
 *   TCP  iiod listens on port 30431, e.g. at 192.168.2.1 over the Pluto's USB
 *        network gadget, or over Wi-Fi/Ethernet. One connection per role.
 *
 * Commands used (each answered by a decimal integer line, negative = -errno):
 *   PRINT                         -> length, then the context XML
 *   TIMEOUT <ms>
 *   READ  <dev> [INPUT|OUTPUT <ch>] <attr>        -> length, then the value
 *   WRITE <dev> [INPUT|OUTPUT <ch>] <attr> <len>  + value bytes
 *   OPEN  <dev> <samples> <mask>
 *   READBUF  <dev> <bytes>   -> chunks: length, mask line (first only), data;
 *                               a zero length ends the reply
 *   WRITEBUF <dev> <bytes>   -> ack, then data is sent, then the result
 *   CLOSE <dev>
 *
 * Sample format: the AD936x RX gives 12-bit samples sign-extended in 16-bit
 * little-endian words; the firmware wants signed 8-bit IQ, so each is shifted
 * right by 4 (saturating). TX expects the 12 bits left-justified, so signed
 * 8-bit IQ is shifted left by 8.
 *
 * Sample rate: the AD936x cannot run below ~2.08 MS/s without a decimating FIR
 * loaded into the chip. Lower rates requested by the firmware are produced by
 * running the radio at an integer multiple >= 2.1 MS/s and averaging groups of
 * samples here (RX), or repeating samples (TX).
 *
 * NOTE: this backend is written to the documented iiod protocol and Pluto
 * attribute set; it has not been run against a Pluto by the author.
 *
 * PortaPack desktop port. GPLv3-or-later derived work.
 */

#include "sdr_backends.hpp"

#if defined(__ANDROID__)
#include "android_usb.hpp"
#include <android/log.h>
#endif

#include <libusb.h>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace sdr {
namespace {

void logf(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
#if defined(__ANDROID__)
    __android_log_write(ANDROID_LOG_INFO, "mayhem-pluto", buf);
#else
    std::fprintf(stderr, "pluto-iiod: %s\n", buf);
#endif
}

constexpr int kIiodPort = 30431;
constexpr int kTimeoutMs = 3000;

/* ======================================================================== */
/* Transport: one bidirectional byte pipe with buffered reads.              */
/* ======================================================================== */

class Pipe {
   public:
    virtual ~Pipe() = default;

    /* Raw I/O. raw_read returns >0 bytes, 0 on timeout, <0 on error. */
    virtual int raw_read(uint8_t* dst, size_t cap, int timeout_ms) = 0;
    virtual bool raw_write(const uint8_t* src, size_t len) = 0;

    bool write_all(const void* src, size_t len) {
        return raw_write(static_cast<const uint8_t*>(src), len);
    }

    bool send_line(const std::string& cmd) {
        const std::string line = cmd + "\r\n";
        return write_all(line.data(), line.size());
    }

    /* Reads one text line (without CR/LF). */
    bool read_line(std::string& out) {
        out.clear();
        for (;;) {
            if (pos_ >= lim_ && !fill()) return false;
            const char c = static_cast<char>(buf_[pos_++]);
            if (c == '\n') return true;
            if (c != '\r') out.push_back(c);
            if (out.size() > 4096) return false;
        }
    }

    /* Reads an integer status/length line; skips blank lines. */
    bool read_int(long& value) {
        std::string line;
        for (int guard = 0; guard < 16; ++guard) {
            if (!read_line(line)) return false;
            size_t i = 0;
            while (i < line.size() && line[i] == ' ') ++i;
            if (i == line.size()) continue;
            char* end = nullptr;
            value = std::strtol(line.c_str() + i, &end, 10);
            return end != line.c_str() + i;
        }
        return false;
    }

    bool read_exact(void* dst, size_t len) {
        uint8_t* d = static_cast<uint8_t*>(dst);
        while (len > 0) {
            if (pos_ >= lim_ && !fill()) return false;
            const size_t n = std::min(len, lim_ - pos_);
            if (d != nullptr) {
                std::memcpy(d, buf_.data() + pos_, n);
                d += n;
            }
            pos_ += n;
            len -= n;
        }
        return true;
    }

    /* One command with a single integer answer. */
    long command(const std::string& cmd) {
        if (!send_line(cmd)) return -EIO;
        long v = 0;
        if (!read_int(v)) return -EIO;
        return v;
    }

    std::mutex mutex;

   protected:
    /* The staging buffer is a multiple of the USB packet size, so a bulk IN
     * request never ends mid-packet (which would overflow). */
    Pipe() : buf_(256 * 1024) {}

   private:
    bool fill() {
        pos_ = lim_ = 0;
        for (int tries = 0; tries < 4; ++tries) {
            const int n = raw_read(buf_.data(), buf_.size(), kTimeoutMs);
            if (n < 0) return false;
            if (n > 0) {
                lim_ = static_cast<size_t>(n);
                return true;
            }
        }
        return false; /* repeated timeouts */
    }

    std::vector<uint8_t> buf_;
    size_t pos_{0};
    size_t lim_{0};
};

/* ---- USB (libusb on a descriptor handed over by Android) ---------------- */

class UsbLink {
   public:
    ~UsbLink() { close(); }

    bool open_fd(int fd) {
        if (libusb_init(&ctx_) != 0) {
            ctx_ = nullptr;
            return false;
        }
        if (libusb_wrap_sys_device(ctx_, static_cast<intptr_t>(fd), &handle_) != 0) {
            logf("libusb_wrap_sys_device failed");
            close();
            return false;
        }
        return claim_iio_interface();
    }

    void close() {
        if (handle_ != nullptr) {
            for (int p = 0; p < pipes_; ++p)
                libusb_control_transfer(handle_, kReqType, kCloseePipe, p, iface_, nullptr, 0, 200);
            if (iface_ >= 0) libusb_release_interface(handle_, iface_);
            libusb_close(handle_);
            handle_ = nullptr;
        }
        if (ctx_ != nullptr) {
            libusb_exit(ctx_);
            ctx_ = nullptr;
        }
        iface_ = -1;
        pipes_ = 0;
    }

    int pipe_count() const { return pipes_; }
    libusb_device_handle* handle() const { return handle_; }
    uint8_t ep_in(int pipe) const { return ep_in_[pipe]; }
    uint8_t ep_out(int pipe) const { return ep_out_[pipe]; }

    /* RESET_PIPES then OPEN_PIPE for each pipe that will be used. */
    bool open_pipes(int count) {
        count = std::min(count, pipes_);
        if (libusb_control_transfer(handle_, kReqType, kResetPipes, 0, iface_, nullptr, 0, 1000) < 0)
            logf("RESET_PIPES failed (continuing)");
        usleep(50 * 1000);
        for (int p = 0; p < count; ++p) {
            if (libusb_control_transfer(handle_, kReqType, kOpenPipe, p, iface_, nullptr, 0, 1000) < 0) {
                logf("OPEN_PIPE %d failed", p);
                return false;
            }
        }
        usleep(50 * 1000);
        pipes_ = count;
        return true;
    }

   private:
    static constexpr uint8_t kReqType = LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_INTERFACE;
    static constexpr uint8_t kResetPipes = 0;
    static constexpr uint8_t kOpenPipe = 1;
    static constexpr uint8_t kCloseePipe = 2;

    bool claim_iio_interface() {
        libusb_device* dev = libusb_get_device(handle_);
        libusb_config_descriptor* cfg = nullptr;
        if (libusb_get_active_config_descriptor(dev, &cfg) != 0 || cfg == nullptr) {
            logf("no config descriptor");
            return false;
        }

        /* The IIO function is the vendor-specific interface named "IIO". */
        int best = -1;
        for (int i = 0; i < cfg->bNumInterfaces && best < 0; ++i) {
            const libusb_interface& itf = cfg->interface[i];
            for (int a = 0; a < itf.num_altsetting; ++a) {
                const libusb_interface_descriptor& d = itf.altsetting[a];
                if (d.bInterfaceClass != LIBUSB_CLASS_VENDOR_SPEC || d.bNumEndpoints < 2) continue;
                unsigned char name[64] = {0};
                if (d.iInterface != 0)
                    libusb_get_string_descriptor_ascii(handle_, d.iInterface, name, sizeof(name) - 1);
                if (std::strcmp(reinterpret_cast<char*>(name), "IIO") == 0 || best < 0) {
                    best = i;
                    ins_.clear();
                    outs_.clear();
                    for (int e = 0; e < d.bNumEndpoints; ++e) {
                        const auto& ep = d.endpoint[e];
                        if ((ep.bmAttributes & 0x3) != LIBUSB_TRANSFER_TYPE_BULK) continue;
                        if (ep.bEndpointAddress & LIBUSB_ENDPOINT_IN) ins_.push_back(ep.bEndpointAddress);
                        else outs_.push_back(ep.bEndpointAddress);
                    }
                    iface_ = d.bInterfaceNumber;
                }
            }
        }
        libusb_free_config_descriptor(cfg);

        pipes_ = static_cast<int>(std::min(ins_.size(), outs_.size()));
        if (iface_ < 0 || pipes_ == 0) {
            logf("no IIO interface (update the Pluto firmware to v0.31 or newer)");
            return false;
        }
        pipes_ = std::min(pipes_, 3);
        for (int p = 0; p < pipes_; ++p) {
            ep_in_[p] = ins_[p];
            ep_out_[p] = outs_[p];
        }
        libusb_set_auto_detach_kernel_driver(handle_, 1);
        if (libusb_claim_interface(handle_, iface_) != 0) {
            logf("cannot claim the IIO interface");
            iface_ = -1;
            return false;
        }
        return true;
    }

    libusb_context* ctx_{nullptr};
    libusb_device_handle* handle_{nullptr};
    int iface_{-1};
    int pipes_{0};
    std::vector<uint8_t> ins_, outs_;
    uint8_t ep_in_[3]{};
    uint8_t ep_out_[3]{};
};

class UsbPipe : public Pipe {
   public:
    UsbPipe(libusb_device_handle* h, uint8_t in, uint8_t out) : h_(h), in_(in), out_(out) {}

    int raw_read(uint8_t* dst, size_t cap, int timeout_ms) override {
        int got = 0;
        const int r = libusb_bulk_transfer(h_, in_, dst, static_cast<int>(cap), &got, timeout_ms);
        if (got > 0) return got;
        if (r == LIBUSB_ERROR_TIMEOUT || r == 0) return 0;
        return -1;
    }

    bool raw_write(const uint8_t* src, size_t len) override {
        while (len > 0) {
            int done = 0;
            const int chunk = static_cast<int>(std::min<size_t>(len, 1 << 20));
            const int r = libusb_bulk_transfer(h_, out_, const_cast<uint8_t*>(src), chunk, &done,
                                               kTimeoutMs);
            if (r != 0 && done <= 0) return false;
            src += done;
            len -= static_cast<size_t>(done);
        }
        return true;
    }

   private:
    libusb_device_handle* h_;
    uint8_t in_, out_;
};

/* ---- TCP ----------------------------------------------------------------- */

class TcpPipe : public Pipe {
   public:
    ~TcpPipe() override {
        if (fd_ >= 0) ::close(fd_);
    }

    bool connect_to(const std::string& host, int port) {
        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        addrinfo* res = nullptr;
        const std::string service = std::to_string(port);
        if (getaddrinfo(host.c_str(), service.c_str(), &hints, &res) != 0 || res == nullptr) return false;

        for (addrinfo* ai = res; ai != nullptr && fd_ < 0; ai = ai->ai_next) {
            int fd = ::socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC, ai->ai_protocol);
            if (fd < 0) continue;
            /* Non-blocking connect with a short timeout, so an absent network
             * Pluto does not stall the baseband loop for long. */
            const int fl = fcntl(fd, F_GETFL, 0);
            fcntl(fd, F_SETFL, fl | O_NONBLOCK);
            int r = ::connect(fd, ai->ai_addr, ai->ai_addrlen);
            if (r != 0 && errno == EINPROGRESS) {
                pollfd p{fd, POLLOUT, 0};
                if (::poll(&p, 1, 1000) == 1) {
                    int err = 0;
                    socklen_t len = sizeof(err);
                    getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len);
                    r = err == 0 ? 0 : -1;
                } else {
                    r = -1;
                }
            }
            if (r == 0) {
                fcntl(fd, F_SETFL, fl);
                int one = 1;
                setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
                fd_ = fd;
            } else {
                ::close(fd);
            }
        }
        freeaddrinfo(res);
        return fd_ >= 0;
    }

    int raw_read(uint8_t* dst, size_t cap, int timeout_ms) override {
        pollfd p{fd_, POLLIN, 0};
        const int pr = ::poll(&p, 1, timeout_ms);
        if (pr == 0) return 0;
        if (pr < 0) return -1;
        const ssize_t n = ::recv(fd_, dst, cap, 0);
        return n > 0 ? static_cast<int>(n) : -1;
    }

    bool raw_write(const uint8_t* src, size_t len) override {
        while (len > 0) {
            const ssize_t n = ::send(fd_, src, len, MSG_NOSIGNAL);
            if (n <= 0) return false;
            src += n;
            len -= static_cast<size_t>(n);
        }
        return true;
    }

   private:
    int fd_{-1};
};

/* ======================================================================== */
/* Context XML: just enough to find devices, channels and scan indexes.     */
/* ======================================================================== */

struct ChannelInfo {
    std::string id;
    bool output{false};
    int scan_index{-1};
};

struct DeviceInfoXml {
    std::string id;
    std::string name;
    std::vector<ChannelInfo> channels;
};

std::map<std::string, std::string> parse_attrs(const std::string& tag) {
    std::map<std::string, std::string> out;
    size_t i = 0;
    while (i < tag.size()) {
        while (i < tag.size() && (tag[i] == ' ' || tag[i] == '\n' || tag[i] == '\t' || tag[i] == '\r')) ++i;
        const size_t k0 = i;
        while (i < tag.size() && tag[i] != '=' && tag[i] != ' ' && tag[i] != '/') ++i;
        const std::string key = tag.substr(k0, i - k0);
        if (i >= tag.size() || tag[i] != '=') {
            ++i;
            continue;
        }
        ++i; /* '=' */
        if (i >= tag.size()) break;
        const char q = tag[i];
        if (q != '"' && q != '\'') continue;
        const size_t v0 = ++i;
        while (i < tag.size() && tag[i] != q) ++i;
        out[key] = tag.substr(v0, i - v0);
        ++i;
    }
    return out;
}

std::vector<DeviceInfoXml> parse_context(const std::string& xml, std::string& description) {
    std::vector<DeviceInfoXml> devices;
    size_t pos = 0;
    while ((pos = xml.find('<', pos)) != std::string::npos) {
        const size_t end = xml.find('>', pos);
        if (end == std::string::npos) break;
        std::string tag = xml.substr(pos + 1, end - pos - 1);
        pos = end + 1;
        if (tag.empty() || tag[0] == '/' || tag[0] == '!' || tag[0] == '?') continue;
        const size_t sp = tag.find_first_of(" \t\r\n/");
        const std::string name = tag.substr(0, sp);
        const std::string rest = sp == std::string::npos ? std::string() : tag.substr(sp);

        if (name == "context") {
            auto a = parse_attrs(rest);
            description = a["description"];
        } else if (name == "device") {
            auto a = parse_attrs(rest);
            DeviceInfoXml d;
            d.id = a["id"];
            d.name = a["name"];
            devices.push_back(std::move(d));
        } else if (name == "channel" && !devices.empty()) {
            auto a = parse_attrs(rest);
            ChannelInfo c;
            c.id = a["id"];
            c.output = a["type"] == "output";
            devices.back().channels.push_back(std::move(c));
        } else if (name == "scan-element" && !devices.empty() && !devices.back().channels.empty()) {
            auto a = parse_attrs(rest);
            if (!a["index"].empty()) devices.back().channels.back().scan_index = std::atoi(a["index"].c_str());
        }
    }
    return devices;
}

/* Builds the hex channel mask OPEN expects (most significant word first). */
std::string channel_mask(const DeviceInfoXml& dev, bool output, const char* a, const char* b) {
    int max_index = 0;
    for (const auto& c : dev.channels) max_index = std::max(max_index, c.scan_index);
    const int words = std::max(1, (max_index + 32) / 32);
    std::vector<uint32_t> mask(words, 0);
    for (const auto& c : dev.channels) {
        if (c.output != output || c.scan_index < 0) continue;
        if (c.id == a || c.id == b) mask[c.scan_index / 32] |= 1u << (c.scan_index % 32);
    }
    std::string out;
    char buf[16];
    for (int w = words - 1; w >= 0; --w) {
        std::snprintf(buf, sizeof(buf), "%08x", mask[w]);
        out += buf;
    }
    return out;
}

/* ======================================================================== */
/* The device                                                               */
/* ======================================================================== */

constexpr double kMinHwRate = 2100000.0;  /* AD936x without a decimating FIR */
constexpr double kMaxHwRate = 61440000.0;
constexpr size_t kRxBufSamples = 65536;   /* hardware samples per OPEN buffer */
constexpr size_t kTxBufSamples = 65536;

class PlutoIiodDevice : public Device {
   public:
    ~PlutoIiodDevice() override { close(); }

    bool open(const std::string& args) override {
        close();
        bool ok = false;
        if (args.rfind("ip:", 0) == 0) {
            ok = open_tcp(args.substr(3));
        } else {
#if defined(__ANDROID__)
            android_usb::UsbDevice usb;
            const std::string key = args.rfind("usb:", 0) == 0 ? args.substr(4) : args;
            if (android_usb::find(key, &android_usb::is_pluto, usb)) ok = open_usb(usb.fd);
#endif
        }
        if (!ok) {
            close();
            return false;
        }
        if (!load_context()) {
            close();
            return false;
        }
        open_ = true;
        logf("opened %s: phy=%s rx=%s tx=%s", args.c_str(), phy_id_.c_str(), rx_id_.c_str(),
             tx_id_.empty() ? "-" : tx_id_.c_str());
        return true;
    }

    void close() override {
        stop_rx_stream();
        stop_tx_stream();
        tx_pipe_ = tx_pipe_holder_ = rx_pipe_ = nullptr;
        tx_usb_.reset();
        rx_usb_.reset();
        ctrl_.reset();
        usb_.reset();
        open_ = false;
    }

    bool is_open() const override { return open_; }

    bool set_sample_rate(double hz) override {
        if (!open_ || hz <= 0) return false;
        /* Integer oversampling for rates the AD936x cannot produce directly. */
        int factor = 1;
        while (hz * factor < kMinHwRate) ++factor;
        const double hw = std::min(hz * factor, kMaxHwRate);
        if (hw != hw_rate_) {
            /* Restart the streams around a rate change; they reopen lazily. */
            stop_rx_stream();
            stop_tx_stream();
            const bool ok = write_attr(phy_id_, "INPUT", "voltage0", "sampling_frequency",
                                       std::to_string(static_cast<long long>(hw)));
            if (!ok) return false;
            hw_rate_ = hw;
            /* Analogue filter at the requested rate (AD936x minimum ~200 kHz). */
            const long long bw = static_cast<long long>(std::max(hz, 200000.0));
            write_attr(phy_id_, "INPUT", "voltage0", "rf_bandwidth", std::to_string(bw));
            write_attr(phy_id_, "OUTPUT", "voltage0", "rf_bandwidth", std::to_string(bw));
        }
        factor_ = factor;
        rate_ = hz;
        acc_count_ = 0;
        return true;
    }

    double sample_rate() const override { return rate_; }

    bool set_center_freq(double hz) override {
        if (!open_) return false;
        if (!write_attr(phy_id_, "OUTPUT", "altvoltage0", "frequency",
                        std::to_string(static_cast<long long>(hz))))
            return false;
        freq_ = hz;
        return true;
    }

    double center_freq() const override { return freq_; }

    bool set_gain(double db) override {
        if (!open_) return false;
        const long long v = static_cast<long long>(std::lround(std::clamp(db, 0.0, 73.0)));
        return write_attr(phy_id_, "INPUT", "voltage0", "hardwaregain", std::to_string(v));
    }

    bool set_gain_mode(bool manual) override {
        if (!open_) return false;
        return write_attr(phy_id_, "INPUT", "voltage0", "gain_control_mode",
                          manual ? "manual" : "slow_attack");
    }

    void gain_range(double& min_db, double& max_db) override {
        min_db = 0.0;
        max_db = 73.0;
    }

    bool set_bandwidth(double hz) override {
        if (!open_) return false;
        return write_attr(phy_id_, "INPUT", "voltage0", "rf_bandwidth",
                          std::to_string(static_cast<long long>(hz)));
    }

    bool set_bias_tee(bool) override { return false; }

    size_t read(int8_t* dst, size_t max_samples) override {
        if (!open_ || rx_pipe_ == nullptr) return 0;
        if (tx_active_) stop_tx_stream();
        if (!rx_active_ && !start_rx_stream()) return 0;

        size_t produced = 0;
        while (produced < max_samples) {
            if (rx_pos_ >= rx_len_) {
                if (!refill_rx()) break;
            }
            /* Average `factor_` hardware samples into one output sample. */
            const int16_t* s = reinterpret_cast<const int16_t*>(rx_raw_.data());
            while (rx_pos_ < rx_len_ && produced < max_samples) {
                acc_i_ += s[rx_pos_ * 2 + 0];
                acc_q_ += s[rx_pos_ * 2 + 1];
                ++rx_pos_;
                if (++acc_count_ >= factor_) {
                    dst[produced * 2 + 0] = to_s8(acc_i_ / factor_);
                    dst[produced * 2 + 1] = to_s8(acc_q_ / factor_);
                    acc_i_ = acc_q_ = 0;
                    acc_count_ = 0;
                    ++produced;
                }
            }
        }
        return produced;
    }

    void stop() override { stop_rx_stream(); }

    /* ---- transmit ---- */

    bool tx_supported() const override { return open_ && !tx_id_.empty(); }

    bool set_tx_frequency(double hz) override {
        if (!tx_supported()) return false;
        return write_attr(phy_id_, "OUTPUT", "altvoltage1", "frequency",
                          std::to_string(static_cast<long long>(hz)));
    }

    bool set_tx_gain(double db) override {
        if (!tx_supported()) return false;
        /* The firmware's TX gain follows the HackRF TX VGA (0..47 dB). The
         * AD936x TX "hardwaregain" is an attenuation, -89.75..0 dB. Map the top
         * of the HackRF span to 0 dB attenuation. */
        const double att = std::clamp(db - 47.0, -89.0, 0.0);
        char v[32];
        std::snprintf(v, sizeof(v), "%.2f", att);
        return write_attr(phy_id_, "OUTPUT", "voltage0", "hardwaregain", v);
    }

    size_t write(const int8_t* src, size_t count) override {
        if (!tx_supported() || count == 0 || tx_pipe_ == nullptr) return 0;
        if (rx_active_) stop_rx_stream();
        if (!tx_active_ && !start_tx_stream()) return 0;

        for (size_t i = 0; i < count; ++i) {
            const int16_t vi = static_cast<int16_t>(src[i * 2 + 0] * 256);
            const int16_t vq = static_cast<int16_t>(src[i * 2 + 1] * 256);
            for (int k = 0; k < factor_; ++k) {
                tx_raw_[tx_fill_ * 2 + 0] = vi;
                tx_raw_[tx_fill_ * 2 + 1] = vq;
                if (++tx_fill_ == kTxBufSamples && !flush_tx()) return i;
            }
        }
        return count;
    }

    void stop_tx() override { stop_tx_stream(); }

   private:
    static int8_t to_s8(int32_t v12) {
        const int32_t v = v12 >> 4;
        return static_cast<int8_t>(std::clamp<int32_t>(v, -128, 127));
    }

    bool open_usb(int fd) {
        usb_ = std::make_unique<UsbLink>();
        if (!usb_->open_fd(fd)) return false;
        const int want = std::min(usb_->pipe_count(), 3);
        if (!usb_->open_pipes(want)) return false;
        auto mk = [&](int p) {
            return std::make_unique<UsbPipe>(usb_->handle(), usb_->ep_in(p), usb_->ep_out(p));
        };
        ctrl_ = mk(0);
        if (usb_->pipe_count() >= 2) rx_usb_ = mk(1);
        if (usb_->pipe_count() >= 3) tx_usb_ = mk(2);
        rx_pipe_ = rx_usb_ ? rx_usb_.get() : ctrl_.get();
        tx_pipe_holder_ = tx_usb_ ? tx_usb_.get() : ctrl_.get();
        tx_pipe_ = tx_pipe_holder_;
        logf("USB IIO interface: %d pipe(s)", usb_->pipe_count());
        return true;
    }

    bool open_tcp(const std::string& host) {
        auto c = std::make_unique<TcpPipe>();
        if (!c->connect_to(host, kIiodPort)) {
            logf("cannot reach iiod at %s:%d", host.c_str(), kIiodPort);
            return false;
        }
        auto r = std::make_unique<TcpPipe>();
        auto t = std::make_unique<TcpPipe>();
        ctrl_ = std::move(c);
        if (r->connect_to(host, kIiodPort)) rx_usb_ = std::move(r);
        if (t->connect_to(host, kIiodPort)) tx_usb_ = std::move(t);
        rx_pipe_ = rx_usb_ ? rx_usb_.get() : ctrl_.get();
        tx_pipe_holder_ = tx_usb_ ? tx_usb_.get() : ctrl_.get();
        tx_pipe_ = tx_pipe_holder_;
        return true;
    }

    bool load_context() {
        std::lock_guard<std::mutex> lk(ctrl_->mutex);
        for (Pipe* p : {ctrl_.get(), rx_usb_.get(), tx_usb_.get()}) {
            if (p != nullptr) p->command("TIMEOUT " + std::to_string(kTimeoutMs));
        }
        if (!ctrl_->send_line("PRINT")) return false;
        long len = 0;
        if (!ctrl_->read_int(len) || len <= 0) {
            logf("PRINT failed (%ld)", len);
            return false;
        }
        std::string xml(static_cast<size_t>(len), '\0');
        if (!ctrl_->read_exact(xml.data(), xml.size())) return false;

        std::string desc;
        const auto devs = parse_context(xml, desc);
        for (const auto& d : devs) {
            if (d.name == "ad9361-phy") phy_id_ = d.id;
            if (d.name == "cf-ad9361-lpc") {
                rx_id_ = d.id;
                rx_mask_ = channel_mask(d, false, "voltage0", "voltage1");
            }
            if (d.name == "cf-ad9361-dds-core-lpc") {
                tx_id_ = d.id;
                tx_mask_ = channel_mask(d, true, "voltage0", "voltage1");
            }
        }
        if (phy_id_.empty() || rx_id_.empty()) {
            logf("not an AD936x context (%s)", desc.c_str());
            return false;
        }
        /* Start with the transmitter LO powered down. */
        if (!tx_id_.empty()) write_attr_locked(phy_id_, "OUTPUT", "altvoltage1", "powerdown", "1");
        return true;
    }

    bool write_attr(const std::string& dev, const char* dir, const char* chn, const char* attr,
                    const std::string& value) {
        if (!ctrl_) return false;
        std::lock_guard<std::mutex> lk(ctrl_->mutex);
        return write_attr_locked(dev, dir, chn, attr, value);
    }

    bool write_attr_locked(const std::string& dev, const char* dir, const char* chn,
                           const char* attr, const std::string& value) {
        std::string payload = value;
        payload.push_back('\0');
        std::string cmd = "WRITE " + dev + " ";
        if (dir != nullptr) cmd += std::string(dir) + " " + chn + " ";
        cmd += std::string(attr) + " " + std::to_string(payload.size());
        if (!ctrl_->send_line(cmd) || !ctrl_->write_all(payload.data(), payload.size())) return false;
        long r = 0;
        if (!ctrl_->read_int(r)) return false;
        if (r < 0) logf("%s %s = %s failed (%ld)", chn ? chn : "", attr, value.c_str(), r);
        return r >= 0;
    }

    /* ---- RX stream ---- */

    bool start_rx_stream() {
        std::unique_lock<std::mutex> lk(rx_pipe_->mutex, std::defer_lock);
        if (rx_pipe_ == ctrl_.get()) lk.lock();
        const long r = rx_pipe_->command("OPEN " + rx_id_ + " " + std::to_string(kRxBufSamples) + " " + rx_mask_);
        if (r < 0) {
            logf("OPEN rx failed (%ld)", r);
            return false;
        }
        rx_raw_.assign(kRxBufSamples * 4, 0);
        rx_pos_ = rx_len_ = 0;
        rx_active_ = true;
        return true;
    }

    bool refill_rx() {
        std::unique_lock<std::mutex> lk(rx_pipe_->mutex, std::defer_lock);
        if (rx_pipe_ == ctrl_.get()) lk.lock();
        const size_t want = kRxBufSamples * 4;
        if (!rx_pipe_->send_line("READBUF " + rx_id_ + " " + std::to_string(want))) return false;
        size_t got = 0;
        bool mask_read = false;
        while (got < want) {
            long n = 0;
            if (!rx_pipe_->read_int(n) || n < 0) {
                logf("READBUF failed (%ld)", n);
                rx_active_ = false;
                return false;
            }
            if (n == 0) break;
            if (!mask_read) {
                std::string mask;
                if (!rx_pipe_->read_line(mask)) return false;
                mask_read = true;
            }
            const size_t take = std::min(static_cast<size_t>(n), want - got);
            if (!rx_pipe_->read_exact(rx_raw_.data() + got, take)) return false;
            if (static_cast<size_t>(n) > take) rx_pipe_->read_exact(nullptr, static_cast<size_t>(n) - take);
            got += take;
        }
        rx_len_ = got / 4;
        rx_pos_ = 0;
        return rx_len_ > 0;
    }

    void stop_rx_stream() {
        if (!rx_active_ || rx_pipe_ == nullptr) {
            rx_active_ = false;
            return;
        }
        std::unique_lock<std::mutex> lk(rx_pipe_->mutex, std::defer_lock);
        if (rx_pipe_ == ctrl_.get()) lk.lock();
        rx_pipe_->command("CLOSE " + rx_id_);
        rx_active_ = false;
        rx_pos_ = rx_len_ = 0;
    }

    /* ---- TX stream ---- */

    bool start_tx_stream() {
        write_attr(phy_id_, "OUTPUT", "altvoltage1", "powerdown", "0");
        std::unique_lock<std::mutex> lk(tx_pipe_->mutex, std::defer_lock);
        if (tx_pipe_ == ctrl_.get()) lk.lock();
        const long r = tx_pipe_->command("OPEN " + tx_id_ + " " + std::to_string(kTxBufSamples) + " " + tx_mask_);
        if (r < 0) {
            logf("OPEN tx failed (%ld)", r);
            return false;
        }
        tx_raw_.assign(kTxBufSamples * 2, 0);
        tx_fill_ = 0;
        tx_active_ = true;
        return true;
    }

    bool flush_tx() {
        std::unique_lock<std::mutex> lk(tx_pipe_->mutex, std::defer_lock);
        if (tx_pipe_ == ctrl_.get()) lk.lock();
        const size_t bytes = tx_fill_ * 4;
        tx_fill_ = 0;
        if (!tx_pipe_->send_line("WRITEBUF " + tx_id_ + " " + std::to_string(bytes))) return false;
        long ack = 0;
        if (!tx_pipe_->read_int(ack) || ack < 0) {
            logf("WRITEBUF refused (%ld)", ack);
            return false;
        }
        if (!tx_pipe_->write_all(tx_raw_.data(), bytes)) return false;
        long r = 0;
        if (!tx_pipe_->read_int(r) || r < 0) {
            logf("WRITEBUF failed (%ld)", r);
            return false;
        }
        return true;
    }

    void stop_tx_stream() {
        if (!tx_active_ || tx_pipe_ == nullptr) {
            tx_active_ = false;
            return;
        }
        {
            std::unique_lock<std::mutex> lk(tx_pipe_->mutex, std::defer_lock);
            if (tx_pipe_ == ctrl_.get()) lk.lock();
            tx_pipe_->command("CLOSE " + tx_id_);
        }
        tx_active_ = false;
        tx_fill_ = 0;
        write_attr(phy_id_, "OUTPUT", "altvoltage1", "powerdown", "1");
    }

    std::unique_ptr<UsbLink> usb_;
    std::unique_ptr<Pipe> ctrl_;
    std::unique_ptr<Pipe> rx_usb_;  /* dedicated RX pipe/connection, if any */
    std::unique_ptr<Pipe> tx_usb_;  /* dedicated TX pipe/connection, if any */
    Pipe* rx_pipe_{nullptr};
    Pipe* tx_pipe_holder_{nullptr};
    Pipe* tx_pipe_{nullptr};

    std::string phy_id_, rx_id_, tx_id_;
    std::string rx_mask_, tx_mask_;

    bool open_{false};
    double rate_{0.0};
    double hw_rate_{0.0};
    double freq_{0.0};
    int factor_{1};

    bool rx_active_{false};
    std::vector<uint8_t> rx_raw_;
    size_t rx_pos_{0};
    size_t rx_len_{0};
    int32_t acc_i_{0}, acc_q_{0};
    int acc_count_{0};

    bool tx_active_{false};
    std::vector<int16_t> tx_raw_;
    size_t tx_fill_{0};
};

}  // namespace

std::vector<DeviceInfo> pluto_enumerate() {
    std::vector<DeviceInfo> out;
#if defined(__ANDROID__)
    for (const auto& usb : android_usb::devices()) {
        if (!android_usb::is_pluto(usb.vid, usb.pid)) continue;
        DeviceInfo info;
        info.driver = "pluto";
        info.args = "usb:" + android_usb::key_of(usb);
        info.name = "PlutoSDR (USB)";
        info.serial = usb.serial;
        out.push_back(std::move(info));
    }
#endif
    /* A Pluto reached over the network: its USB Ethernet gadget answers at
     * 192.168.2.1 by default; another host can be set with MAYHEM_PLUTO_IP. */
    const char* ip = std::getenv("MAYHEM_PLUTO_IP");
    DeviceInfo net;
    net.driver = "pluto";
    net.args = std::string("ip:") + ((ip && *ip) ? ip : "192.168.2.1");
    net.name = "PlutoSDR (network " + net.args.substr(3) + ")";
    out.push_back(std::move(net));
    return out;
}

std::unique_ptr<Device> pluto_open(const std::string& args) {
    auto dev = std::make_unique<PlutoIiodDevice>();
    if (!dev->open(args)) return nullptr;
    return dev;
}

}  // namespace sdr
