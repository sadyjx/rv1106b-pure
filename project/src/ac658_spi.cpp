#include "ac658_frame.hpp"
#include "ac658_spi.hpp"

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <ctime>

#include <fcntl.h>
#include <linux/spi/spidev.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace Rv1106 {
namespace Ac658 {

namespace {

void SetErr(std::string* err, const std::string& msg)
{
    if (err)
        *err = msg;
}

std::string ErrnoText(const char* what)
{
    return std::string(what) + ": " + std::strerror(errno);
}

}  // namespace

SpiDev::~SpiDev() { Close(); }

bool SpiDev::Open(const std::string& path, uint32_t speed_hz, std::string* err)
{
    Close();
    if (path.empty() || speed_hz == 0) {
        SetErr(err, "spi path or speed invalid");
        return false;
    }

    const int fd = ::open(path.c_str(), O_RDWR);
    if (fd < 0) {
        SetErr(err, ErrnoText(path.c_str()));
        return false;
    }

    uint32_t mode = SPI_MODE_0;
    uint8_t  bits = 8;
    if (ioctl(fd, SPI_IOC_WR_MODE32, &mode) < 0 ||
        ioctl(fd, SPI_IOC_WR_BITS_PER_WORD, &bits) < 0 ||
        ioctl(fd, SPI_IOC_WR_MAX_SPEED_HZ, &speed_hz) < 0) {
        SetErr(err, ErrnoText("spi setup"));
        ::close(fd);
        return false;
    }

    fd_       = fd;
    path_     = path;
    speed_hz_ = speed_hz;
    return true;
}

void SpiDev::Close()
{
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
    path_.clear();
    speed_hz_ = 0;
    have_xfer_ = false;
    (void)last_xfer_;
}

void SpiDev::Pace()
{
    pace_timed_ = false;
    if (!have_xfer_ || pace_us_ <= 0)
        return;
    struct timespec a, b;
    if (time_ioctl_)
        clock_gettime(CLOCK_MONOTONIC, &a);
    struct timespec req;
    req.tv_sec  = pace_us_ / 1000000;
    req.tv_nsec = static_cast<long>(pace_us_ % 1000000) * 1000L;
    while (clock_nanosleep(CLOCK_MONOTONIC, 0, &req, &req) == EINTR) {
    }
    if (!time_ioctl_)
        return;
    clock_gettime(CLOCK_MONOTONIC, &b);
    last_pace_us_ = (b.tv_sec - a.tv_sec) * 1000000LL + (b.tv_nsec - a.tv_nsec) / 1000;
    pace_timed_   = true;
}

bool SpiDev::Transfer(const uint8_t* tx, uint8_t* rx, std::size_t len, std::string* err)
{
    if (fd_ < 0) {
        SetErr(err, "spi not open");
        return false;
    }
    if (!tx || !rx || len == 0 || len > 0xFFFFFFFFu) {
        SetErr(err, "spi transfer buffer invalid");
        return false;
    }

    Pace();

    spi_ioc_transfer xfer;
    std::memset(&xfer, 0, sizeof(xfer));
    xfer.tx_buf        = static_cast<__u64>(reinterpret_cast<uintptr_t>(tx));
    xfer.rx_buf        = static_cast<__u64>(reinterpret_cast<uintptr_t>(rx));
    xfer.len           = static_cast<uint32_t>(len);
    xfer.speed_hz      = speed_hz_;
    xfer.bits_per_word = 8;

    ioctl_timed_ = false;
    int rc       = 0;
    if (time_ioctl_) {
        struct timespec a, b;
        clock_gettime(CLOCK_MONOTONIC, &a);
        rc = ioctl(fd_, SPI_IOC_MESSAGE(1), &xfer);
        clock_gettime(CLOCK_MONOTONIC, &b);
        last_ioctl_us_ = (b.tv_sec - a.tv_sec) * 1000000LL + (b.tv_nsec - a.tv_nsec) / 1000;
        ioctl_timed_   = true;
    } else {
        rc = ioctl(fd_, SPI_IOC_MESSAGE(1), &xfer);
    }
    have_xfer_ = true;
    if (rc < 0) {
        SetErr(err, ErrnoText("SPI_IOC_MESSAGE"));
        return false;
    }
    return true;
}

}  // namespace Ac658
}  // namespace Rv1106
