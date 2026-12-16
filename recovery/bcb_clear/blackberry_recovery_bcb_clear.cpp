#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <linux/fs.h>
#include <sys/ioctl.h>

#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr size_t kBlockSize = 512;
constexpr char kPermPath[] = "/dev/block/bootdevice/by-name/perm";
constexpr unsigned kLunaBlocks = 512;
constexpr unsigned kLunaDirectoryBlocks = 9;
constexpr unsigned kDirectorySlots = 62;
constexpr size_t kNameOffset = 0x30;
constexpr size_t kBcbSize = 2048;
constexpr std::string_view kRecordName = "bootcontrolblock";
constexpr std::string_view kRecoveryCommand = "boot-recovery";
constexpr std::string_view kEmptyRecoveryArguments = "recovery\n";
constexpr size_t kDataOffset = kNameOffset + kRecordName.size();
constexpr unsigned kRecordBlocks = (kDataOffset + kBcbSize + kBlockSize - 1) / kBlockSize;
using Block = std::array<uint8_t, kBlockSize>;

[[noreturn]] void Fail(const char* message) {
    throw std::runtime_error(message);
}

[[noreturn]] void FailIo(const char* operation) {
    throw std::runtime_error(std::string(operation) + ": " + std::strerror(errno));
}

uint32_t Get(const uint8_t* bytes, size_t offset, unsigned count) {
    uint32_t value = 0;
    for (unsigned index = 0; index < count; ++index) {
        value |= static_cast<uint32_t>(bytes[offset + index]) << (index * 8);
    }
    return value;
}

void Put(uint8_t* bytes, size_t offset, unsigned count, uint32_t value) {
    for (unsigned index = 0; index < count; ++index) {
        bytes[offset + index] = static_cast<uint8_t>(value >> (index * 8));
    }
}

uint32_t Crc(const uint8_t* data, size_t size) {
    uint32_t value = 0xffffffffU;
    for (size_t index = 0; index < size; ++index) {
        value ^= data[index];
        for (unsigned bit = 0; bit < 8; ++bit) {
            value = (value >> 1) ^ ((value & 1U) ? 0xedb88320U : 0U);
        }
    }
    return ~value;
}

uint32_t NameHash(std::string_view name) {
    uint32_t hash = 0x811c9dc5U;
    for (unsigned char byte : name) {
        hash = (hash * 0x01000193U) ^ byte;
    }
    return hash;
}

bool Zero(const uint8_t* begin, const uint8_t* end) {
    return std::all_of(begin, end, [](uint8_t byte) { return byte == 0; });
}

unsigned PhysicalSectorSize(int fd, dev_t disk) {
    unsigned size = 0;
    if (ioctl(fd, BLKPBSZGET, &size) == 0) return size;
    // Some recovery policies restrict this ioctl. Read the same queue value
    // from sysfs, using the device number of the already-open partition.
    char path[96];
    std::snprintf(path, sizeof(path), "/sys/dev/block/%u:%u/../queue/physical_block_size",
                  major(disk), minor(disk));
    FILE* input = std::fopen(path, "re");
    if (!input) FailIo("read perm physical sector size");
    char extra;
    const int fields = std::fscanf(input, "%u %c", &size, &extra);
    std::fclose(input);
    if (fields != 1) Fail("invalid perm physical sector size");
    return size;
}

class Image {
  public:
    Image(const char* path, bool writable, bool device) : writable_(writable) {
        struct stat before {};
        if ((device ? stat(path, &before) : lstat(path, &before)) != 0) FailIo("stat image");
        if (device ? !S_ISBLK(before.st_mode) : !S_ISREG(before.st_mode)) {
            Fail(device ? "perm is not a block device" : "expected a regular image file");
        }
        const int flags = (writable ? O_RDWR : O_RDONLY) | O_CLOEXEC | O_NONBLOCK;
        const int extra_flags = device ? (writable ? O_EXCL : 0) : O_NOFOLLOW;
        fd_ = open(path, flags | extra_flags);
        if (fd_ < 0) FailIo("open image");
        try {
            struct stat opened {};
            if (fstat(fd_, &opened) != 0) FailIo("fstat image");
            if ((device ? !S_ISBLK(opened.st_mode) : !S_ISREG(opened.st_mode)) ||
                opened.st_dev != before.st_dev || opened.st_ino != before.st_ino ||
                opened.st_rdev != before.st_rdev) {
                Fail("image changed while opening it");
            }
            if (!device && writable && opened.st_nlink != 1) Fail("image has multiple hard links");

            uint64_t size = opened.st_size;
            if (device && ioctl(fd_, BLKGETSIZE64, &size) != 0) FailIo("get perm size");
            if (device && writable) {
                unsigned logical = 0;
                if (ioctl(fd_, BLKSSZGET, &logical) != 0) FailIo("get perm logical sector size");
                if (logical != kBlockSize || PhysicalSectorSize(fd_, opened.st_rdev) != kBlockSize) {
                    Fail("perm requires both sector sizes to be 512 bytes");
                }
            }
            if (size < kBlockSize || size % kBlockSize != 0) {
                Fail("image must contain whole 512-byte blocks");
            }
            blocks_ = size / kBlockSize;
            if ((writable || !device) && flock(fd_, (writable ? LOCK_EX : LOCK_SH) | LOCK_NB) != 0) {
                FailIo("lock image");
            }
        } catch (...) {
            close(fd_);
            throw;
        }
    }

    Image(const Image&) = delete;
    Image& operator=(const Image&) = delete;
    ~Image() { close(fd_); }

    uint64_t size_blocks() const { return blocks_; }

    Block Read(unsigned block) const {
        Block output{};
        const off_t offset = Offset(block);
        size_t completed = 0;
        while (completed < output.size()) {
            const ssize_t count = pread(fd_, output.data() + completed, output.size() - completed,
                                        offset + completed);
            if (count < 0 && errno == EINTR) continue;
            if (count < 0) FailIo("read image");
            if (count == 0) Fail("short image read");
            completed += count;
        }
        return output;
    }

    void Write(unsigned block, const Block& bytes) const {
        if (!writable_) Fail("read-only input");
        const off_t offset = Offset(block);
        ssize_t count;
        do {
            count = pwrite(fd_, bytes.data(), bytes.size(), offset);
        } while (count < 0 && errno == EINTR);
        if (count < 0) FailIo("write image");
        if (count != static_cast<ssize_t>(bytes.size())) Fail("short image write");
    }

    void Sync() const {
        int result;
        do {
            result = fdatasync(fd_);
        } while (result != 0 && errno == EINTR);
        if (result != 0) FailIo("sync image");
    }

  private:
    off_t Offset(unsigned block) const {
        if (block >= blocks_) Fail("I/O would exceed the image");
        return static_cast<off_t>(block) * kBlockSize;
    }

    int fd_;
    uint64_t blocks_;
    bool writable_;
};

enum class RecordState { kMissing, kCleared, kPlainRecovery, kOther };

struct DirectorySlot {
    unsigned block = 0;
    unsigned index = 0;
    Block original{};

    size_t offset() const { return 12 + index * 8; }
};

struct Record {
    RecordState state = RecordState::kMissing;
    DirectorySlot slot;
    std::array<uint8_t, kRecordBlocks * kBlockSize> bytes{};
};

struct Volume {
    Record bcb;
    unsigned first_data = 0;
    std::vector<bool> reserved;
};

RecordState Classify(const uint8_t* data) {
    if (Zero(data, data + kBcbSize)) return RecordState::kCleared;
    if (std::memcmp(data, kRecoveryCommand.data(), kRecoveryCommand.size()) != 0 ||
        !Zero(data + kRecoveryCommand.size(), data + 64)) {
        return RecordState::kOther;
    }
    if (Zero(data + 64, data + kBcbSize) ||
        (std::memcmp(data + 64, kEmptyRecoveryArguments.data(), kEmptyRecoveryArguments.size()) == 0 &&
         Zero(data + 64 + kEmptyRecoveryArguments.size(), data + kBcbSize))) {
        return RecordState::kPlainRecovery;
    }
    return RecordState::kOther;
}

Volume ReadVolume(const Image& image) {
    const auto header = image.Read(0);
    const unsigned volume_blocks = Get(header.data(), 4, 2);
    const unsigned directory_blocks = Get(header.data(), 6, 2);
    if (Get(header.data(), 0, 2) != 0xfade || header[2] != 3 || header[3] != 9 ||
        Get(header.data(), 0x5c, 4) != Crc(header.data(), 0x5c) ||
        directory_blocks == 0 || directory_blocks >= volume_blocks ||
        volume_blocks > image.size_blocks()) {
        Fail("invalid or unsupported VTNVFS v3 volume header");
    }

    Volume volume;
    volume.first_data = directory_blocks + 1;
    volume.reserved.resize(volume_blocks);
    const uint32_t wanted_hash = NameHash(kRecordName);
    for (unsigned block = 1; block <= directory_blocks; ++block) {
        const auto directory = image.Read(block);
        if (Get(directory.data(), 8, 4) != 0xf0deed0f ||
            Get(directory.data(), 508, 4) != Crc(directory.data(), 508) ||
            (directory[7] & 0xc0) != 0) {
            Fail("invalid VTNVFS directory block");
        }
        for (unsigned slot = 0; slot < kDirectorySlots; ++slot) {
            if ((directory[slot / 8] & (1U << (slot % 8))) == 0) continue;
            const size_t entry = 12 + slot * 8;
            const unsigned first = Get(directory.data(), entry + 4, 2);
            const unsigned count = Get(directory.data(), entry + 6, 2);
            if (first < volume.first_data || count == 0 || first + count > volume_blocks) {
                Fail("an active extent is outside the VTNVFS data area");
            }
            for (unsigned index = first; index < first + count; ++index) {
                if (volume.reserved[index]) Fail("active VTNVFS extents overlap");
                volume.reserved[index] = true;
            }
            if (Get(directory.data(), entry, 4) != wanted_hash) continue;

            const auto first_block = image.Read(first);
            const unsigned name_size = first_block[5];
            const size_t data_offset = kNameOffset + ((name_size + 3U) & ~3U);
            if (first_block[4] != 0x33 || name_size == 0 || name_size >= 128 ||
                Get(first_block.data(), 0, 4) != Crc(first_block.data() + 4, data_offset - 4) ||
                Get(first_block.data(), 8, 4) != wanted_hash ||
                Get(first_block.data(), 12, 2) != first ||
                Get(first_block.data(), 14, 2) != count) {
                Fail("a matching directory hash points to an invalid record header");
            }
            if (name_size != kRecordName.size() ||
                std::memcmp(first_block.data() + kNameOffset, kRecordName.data(), name_size) != 0) {
                continue;
            }
            if (volume.bcb.state != RecordState::kMissing) Fail("multiple active bootcontrolblock records");
            if (count != kRecordBlocks || Get(first_block.data(), 0x10, 4) != kBcbSize) {
                Fail("bootcontrolblock has unsupported geometry");
            }
            volume.bcb.slot = {block, slot, directory};
            std::copy(first_block.begin(), first_block.end(), volume.bcb.bytes.begin());
            for (unsigned index = 1; index < count; ++index) {
                const auto next = image.Read(first + index);
                std::copy(next.begin(), next.end(), volume.bcb.bytes.begin() + index * kBlockSize);
            }
            const uint8_t* bcb = volume.bcb.bytes.data() + kDataOffset;
            if (Get(first_block.data(), 0x18, 4) != Crc(bcb, kBcbSize)) {
                Fail("invalid bootcontrolblock payload checksum");
            }
            volume.bcb.state = Classify(bcb);
        }
    }
    return volume;
}

unsigned ReplacementExtent(const Volume& volume) {
    unsigned free_blocks = 0;
    for (unsigned block = volume.first_data; block < volume.reserved.size(); ++block) {
        free_blocks = volume.reserved[block] ? 0 : free_blocks + 1;
        if (free_blocks == kRecordBlocks) return block + 1 - kRecordBlocks;
    }
    Fail("no unused contiguous VTNVFS extent can hold a replacement");
}

void ClearRecord(const Image& image, const Volume& volume) {
    const Record& record = volume.bcb;
    const DirectorySlot& slot = record.slot;
    const uint32_t generation = Get(record.bytes.data(), 0x14, 4);
    if (generation == std::numeric_limits<uint32_t>::max()) Fail("generation counter exhausted");
    const auto timestamp = std::time(nullptr);
    if (timestamp < 0 || static_cast<uint64_t>(timestamp) > std::numeric_limits<uint32_t>::max()) {
        Fail("clock is outside the VTNVFS timestamp range");
    }
    const unsigned first = ReplacementExtent(volume);

    auto replacement = record.bytes;
    std::fill(replacement.begin() + kDataOffset, replacement.end(), 0);
    Put(replacement.data(), 12, 2, first);
    Put(replacement.data(), 0x14, 4, generation + 1);
    Put(replacement.data(), 0x18, 4, Crc(replacement.data() + kDataOffset, kBcbSize));
    Put(replacement.data(), 0x20, 4, static_cast<uint32_t>(timestamp));
    Put(replacement.data(), 0, 4, Crc(replacement.data() + 4, kDataOffset - 4));

    for (unsigned index = 0; index < kRecordBlocks; ++index) {
        Block part{};
        std::copy_n(replacement.begin() + index * kBlockSize, kBlockSize, part.begin());
        image.Write(first + index, part);
    }
    image.Sync();
    for (unsigned index = 0; index < kRecordBlocks; ++index) {
        const auto part = image.Read(first + index);
        if (!std::equal(part.begin(), part.end(), replacement.begin() + index * kBlockSize)) {
            Fail("staged replacement did not read back correctly");
        }
    }

    // Publish the new extent in one directory-sector write. The same commit
    // drops the old pointer and leaves the old extent unreferenced.
    if (image.Read(slot.block) != slot.original) Fail("directory changed before the commit");
    auto directory = slot.original;
    Put(directory.data(), slot.offset() + 4, 2, first);
    Put(directory.data(), 508, 4, Crc(directory.data(), 508));
    image.Write(slot.block, directory);
    image.Sync();
    if (image.Read(slot.block) != directory) Fail("directory commit did not read back correctly");
    const auto verified = ReadVolume(image);
    if (verified.bcb.state != RecordState::kCleared || verified.bcb.bytes != replacement) {
        Fail("committed bootcontrolblock could not be verified");
    }
}

#ifdef __ANDROID__
std::string Property(const char* name) {
    char value[PROP_VALUE_MAX]{};
    __system_property_get(name, value);
    return value;
}
#endif

Volume ReadSupportedVolume(const Image& image, bool luna) {
    auto volume = ReadVolume(image);
    if (luna && (image.size_blocks() != kLunaBlocks || volume.reserved.size() != kLunaBlocks ||
                 volume.first_data != kLunaDirectoryBlocks + 1)) {
        Fail("perm does not match the ACT575 Luna geometry");
    }
    return volume;
}

bool ShouldClear(RecordState state) {
    if (state == RecordState::kPlainRecovery) return true;
    if (state == RecordState::kOther) {
        std::puts("BlackBerry BCB: preserved a request with other content or recovery arguments");
    }
    return false;
}

void Clear(const char* path, bool device, bool luna) {
    {
        const Image read_only(path, false, device);
        if (!ShouldClear(ReadSupportedVolume(read_only, luna).bcb.state)) return;
    }

    // Re-read under the exclusive write open so a changed record is classified
    // again before any bytes are written.
    const Image writable(path, true, device);
    const auto volume = ReadSupportedVolume(writable, luna);
    if (!ShouldClear(volume.bcb.state)) return;
    ClearRecord(writable, volume);
    std::puts("BlackBerry BCB: cleared bootcontrolblock and verified readback");
}

}  // namespace

int main(int argc, char* argv[]) {
    try {
#ifdef __ANDROID__
        (void)argv;
        if (argc != 1) Fail("this recovery helper takes no arguments");
        const auto product = Property("ro.product.device");
        const bool luna = product == "luna" || product == "bbe100";
        if (!luna && product != "athena" && product != "bbf100") Fail("unsupported device");
        if (Property("init.svc.recovery") != "running") Fail("Recovery must be running");
        const auto daemon = Property("init.svc.vtnvfsd");
        if (!daemon.empty() && daemon != "stopped") Fail("the stock VTNVFS daemon is active");
        Clear(kPermPath, true, luna);
#else
        // Compile the same writer for tests on regular files.
        if (argc != 3 || (std::string_view(argv[1]) != "athena" &&
                          std::string_view(argv[1]) != "luna")) {
            Fail("usage: blackberry_recovery_bcb_clear (athena|luna) IMAGE");
        }
        Clear(argv[2], false, std::string_view(argv[1]) == "luna");
#endif
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "BlackBerry BCB: %s\n", error.what());
        return 1;
    }
}
