#include "pipe_sync.hpp"

#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstring>
#include <format>
#include <stdexcept>

namespace cxxprobe::sandbox::detail {

// ── SyncEnd ────────────────────────────────────────────────────────────────

SyncEnd::~SyncEnd() {
    if (fd_ >= 0) {
        ::close(fd_);
    }
}

SyncEnd::SyncEnd(SyncEnd&& other) noexcept : fd_{other.fd_} { other.fd_ = -1; }

namespace {

// Wire format constants — 5-byte datagram: [1-byte tag][4-byte LE payload].
// SOCK_SEQPACKET delivers exactly one datagram per send/recv pair.
constexpr std::size_t kWireSize = 5;
constexpr unsigned kByte = 8;
constexpr uint32_t kByteMask = 0xFFU;

std::array<uint8_t, kWireSize> encode(SyncMsg msg, int err_payload) {
    std::array<uint8_t, kWireSize> buf{};
    buf[0] = static_cast<uint8_t>(msg);
    uint32_t val{};
    std::memcpy(&val, &err_payload, sizeof(val));
    buf[1] = static_cast<uint8_t>(val & kByteMask);
    buf[2] = static_cast<uint8_t>((val >> kByte) & kByteMask);
    buf[3] = static_cast<uint8_t>((val >> (2 * kByte)) & kByteMask);
    buf[4] = static_cast<uint8_t>((val >> (3 * kByte)) & kByteMask);
    return buf;
}

int decode_payload(const std::array<uint8_t, kWireSize>& buf) {
    uint32_t val = static_cast<uint32_t>(buf[1]) | (static_cast<uint32_t>(buf[2]) << kByte) |
                   (static_cast<uint32_t>(buf[3]) << (2 * kByte)) |
                   (static_cast<uint32_t>(buf[4]) << (3 * kByte));
    int err{};
    std::memcpy(&err, &val, sizeof(err));
    return err;
}

}  // namespace

void SyncEnd::send(SyncMsg msg, int err_payload, int descriptor) const {
    auto buf = encode(msg, err_payload);
    iovec vec{.iov_base = buf.data(), .iov_len = buf.size()};
    alignas(cmsghdr) std::array<char, CMSG_SPACE(sizeof(int))> control{};
    msghdr message{};
    message.msg_iov = &vec;
    message.msg_iovlen = 1;
    if (descriptor >= 0) {
        message.msg_control = control.data();
        message.msg_controllen = control.size();
        auto* header = CMSG_FIRSTHDR(&message);
        header->cmsg_level = SOL_SOCKET;
        header->cmsg_type = SCM_RIGHTS;
        header->cmsg_len = CMSG_LEN(sizeof(int));
        std::memcpy(CMSG_DATA(header), &descriptor, sizeof(descriptor));
    }
    ssize_t n = ::sendmsg(fd_, &message, MSG_NOSIGNAL);
    if (n < 0) {
        throw std::runtime_error{std::format("SyncEnd::send write: {}", std::strerror(errno))};
    }
}

void SyncEnd::receive_credentials() const {
    constexpr int enabled = 1;
    if (::setsockopt(fd_, SOL_SOCKET, SO_PASSCRED, &enabled, sizeof(enabled)) != 0) {
        throw std::runtime_error{"sandbox: cannot enable workload credentials"};
    }
}

SyncMsg SyncEnd::recv(pid_t* sender, int* payload, int* descriptor, bool allow_eof) const {
    std::array<uint8_t, kWireSize> buf{};
    iovec vec{.iov_base = buf.data(), .iov_len = buf.size()};
    alignas(cmsghdr) std::array<char, CMSG_SPACE(sizeof(ucred)) + CMSG_SPACE(sizeof(int))>
        control{};
    msghdr msg{};
    msg.msg_iov = &vec;
    msg.msg_iovlen = 1;
    msg.msg_control = control.data();
    msg.msg_controllen = control.size();
    ssize_t n = ::recvmsg(fd_, &msg, MSG_CMSG_CLOEXEC);
    if (n < 0) {
        throw std::runtime_error{std::format("SyncEnd::recv read: {}", std::strerror(errno))};
    }
    if (n == 0) {
        if (allow_eof) {
            return SyncMsg::PeerClosed;
        }
        throw std::runtime_error{"SyncEnd::recv: peer closed connection unexpectedly"};
    }
    if (static_cast<std::size_t>(n) != buf.size()) {
        throw std::runtime_error{std::format("SyncEnd::recv: short read ({}/{})", n, buf.size())};
    }

    pid_t peer = 0;
    int received_fd = -1;
    for (auto* header = CMSG_FIRSTHDR(&msg); header != nullptr;
         header = CMSG_NXTHDR(&msg, header)) {
        if (header->cmsg_level == SOL_SOCKET && header->cmsg_type == SCM_CREDENTIALS &&
            header->cmsg_len == CMSG_LEN(sizeof(ucred))) {
            ucred credentials{};
            std::memcpy(&credentials, CMSG_DATA(header), sizeof(credentials));
            peer = credentials.pid;
        } else if (header->cmsg_level == SOL_SOCKET && header->cmsg_type == SCM_RIGHTS &&
                   header->cmsg_len == CMSG_LEN(sizeof(int))) {
            std::memcpy(&received_fd, CMSG_DATA(header), sizeof(received_fd));
        }
    }
    auto tag = static_cast<SyncMsg>(buf[0]);
    if (received_fd >= 0 && (descriptor == nullptr || tag != SyncMsg::OutputReady)) {
        ::close(received_fd);
        throw std::runtime_error{"sandbox: unexpected output descriptor"};
    }
    if (tag == SyncMsg::Error) {
        throw std::runtime_error{std::format("SyncEnd::recv: peer reported error: {}",
                                             std::strerror(decode_payload(buf)))};
    }
    if (descriptor != nullptr) {
        *descriptor = received_fd;
    }
    if (sender != nullptr) {
        *sender = peer;
    }
    if (payload != nullptr) {
        *payload = decode_payload(buf);
    }
    return tag;
}

// ── SyncChannel ────────────────────────────────────────────────────────────

SyncChannel::SyncChannel() : fds_{-1, -1} {
    if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, fds_.data()) < 0) {
        throw std::runtime_error{std::format("socketpair: {}", std::strerror(errno))};
    }
}

SyncChannel::~SyncChannel() {
    // fds that weren't transferred to a SyncEnd still need closing.
    for (int& fd : fds_) {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    }
}

SyncEnd SyncChannel::parent_end() {
    // Parent takes fds_[0]; close fds_[1] so only the child inherits it.
    if (fds_[1] >= 0) {
        ::close(fds_[1]);
        fds_[1] = -1;
    }
    int fd = fds_[0];
    fds_[0] = -1;
    return SyncEnd{fd};
}

SyncEnd SyncChannel::child_end() {
    // Child takes fds_[1]; close fds_[0] so the parent doesn't leak it.
    if (fds_[0] >= 0) {
        ::close(fds_[0]);
        fds_[0] = -1;
    }
    int fd = fds_[1];
    fds_[1] = -1;
    return SyncEnd{fd};
}

std::pair<SyncEnd, SyncEnd> SyncChannel::split() {
    // Transfer both fds without closing either. Used with clone() where
    // both processes start with inherited copies of all fds; SOCK_CLOEXEC
    // ensures the fd each side doesn't own is closed on exec().
    int parent_fd = fds_[0];
    int child_fd = fds_[1];
    fds_[0] = -1;
    fds_[1] = -1;
    return {SyncEnd{parent_fd}, SyncEnd{child_fd}};
}

}  // namespace cxxprobe::sandbox::detail
