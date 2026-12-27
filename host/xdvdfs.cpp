#include "xdvdfs.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <vector>

XdvdfsImage g_xdvdfsImage;

namespace
{
    constexpr uint64_t kSectorSize = 2048;
    constexpr uint64_t kVolumeDescriptorOffset = 0x10000;
    constexpr char kMagic[20] = { 'M','I','C','R','O','S','O','F','T','*','X','B','O','X','*','M','E','D','I','A' };

    std::string ToUpper(const std::string& s)
    {
        std::string result = s;
        std::transform(result.begin(), result.end(), result.begin(), [](unsigned char c) { return (char)std::toupper(c); });
        return result;
    }

    std::vector<std::string> SplitPath(const std::string& path)
    {
        std::vector<std::string> parts;
        std::string current;
        for (char c : path)
        {
            if (c == '\\' || c == '/')
            {
                if (!current.empty())
                {
                    parts.push_back(current);
                    current.clear();
                }
            }
            else
            {
                current.push_back(c);
            }
        }
        if (!current.empty())
        {
            parts.push_back(current);
        }
        return parts;
    }
}

bool XdvdfsImage::Open(const std::string& isoPath)
{
    file_.open(isoPath, std::ios::binary);
    if (!file_.is_open())
    {
        return false;
    }

    file_.seekg((std::streamoff)kVolumeDescriptorOffset);
    char magic[20];
    file_.read(magic, 20);
    if (std::memcmp(magic, kMagic, 20) != 0)
    {
        return false;
    }

    uint32_t rootSector = 0, rootSize = 0;
    file_.read(reinterpret_cast<char*>(&rootSector), 4);
    file_.read(reinterpret_cast<char*>(&rootSize), 4);
    rootSector_ = rootSector;
    rootSize_ = rootSize;

    return true;
}

bool XdvdfsImage::SearchDirectory(uint32_t tableSector, uint32_t tableSize, const std::string& name, XdvdfsEntry& outEntry)
{
    std::vector<uint8_t> table(tableSize);
    {
        std::lock_guard<std::mutex> lock(fileMutex_);
        file_.seekg((std::streamoff)((uint64_t)tableSector * kSectorSize));
        file_.read(reinterpret_cast<char*>(table.data()), tableSize);
    }

    const std::string target = ToUpper(name);
    uint32_t entryOffset = 0; // BST root is the entry at offset 0 of the table

    while (true)
    {
        // Header is 14 bytes (left:u16, right:u16, start_sector:u32, file_size:u32,
        // attributes:u8, name_length:u8); bail out if that alone doesn't fit.
        if ((uint64_t)entryOffset + 14 > tableSize)
        {
            break;
        }

        uint16_t leftOffset, rightOffset;
        uint32_t startSector, fileSize;
        uint8_t attributes, nameLength;

        std::memcpy(&leftOffset, &table[entryOffset + 0], 2);
        std::memcpy(&rightOffset, &table[entryOffset + 2], 2);
        std::memcpy(&startSector, &table[entryOffset + 4], 4);
        std::memcpy(&fileSize, &table[entryOffset + 8], 4);
        attributes = table[entryOffset + 12];
        nameLength = table[entryOffset + 13];

        // Confirmed via real captured directory bytes: inter-entry padding is 0xFF-filled.
        // An empty directory table (or a read that landed entirely in padding) shows up
        // as an all-0xFF "entry" -- nameLength 0xFF is not a real name length.
        if (nameLength == 0xFF)
        {
            break;
        }

        if ((uint64_t)entryOffset + 14 + nameLength > tableSize)
        {
            break;
        }

        const std::string entryName = ToUpper(std::string(reinterpret_cast<char*>(&table[entryOffset + 14]), nameLength));

        // The on-disk tree is ordered by UPPERCASE-folded names. The case matters for
        // '_' (0x5F), which sorts after 'A'-'Z' but before 'a'-'z': a lowercase fold
        // (Finding 30) or a raw byte comparison (its first fix) takes the wrong branch
        // for some names (Finding 191).
        if (target == entryName)
        {
            outEntry.startSector = startSector;
            outEntry.fileSize = fileSize;
            outEntry.isDirectory = (attributes & 0x10) != 0;
            return true;
        }

        if (target < entryName)
        {
            // Confirmed via real captured data (a genuine right_offset=0 on a non-root
            // entry): 0 is also a "no child" sentinel alongside 0xFFFF, not a pointer
            // back to the root entry at offset 0 -- treating 0 as a real offset here
            // caused an infinite loop cycling back to the root.
            if (leftOffset == 0xFFFF || leftOffset == 0) break;
            entryOffset = (uint32_t)leftOffset * 4;
        }
        else
        {
            if (rightOffset == 0xFFFF || rightOffset == 0) break;
            entryOffset = (uint32_t)rightOffset * 4;
        }
    }

    // Fallback: scan the whole table, in case a disc's tree is not ordered as expected.
    uint32_t linearOffset = 0;
    while ((uint64_t)linearOffset + 14 <= tableSize)
    {
        uint32_t startSector, fileSize;
        uint8_t attributes, nameLength;
        std::memcpy(&startSector, &table[linearOffset + 4], 4);
        std::memcpy(&fileSize, &table[linearOffset + 8], 4);
        attributes = table[linearOffset + 12];
        nameLength = table[linearOffset + 13];
        if (nameLength == 0xFF)
        {
            // Entries never cross a sector boundary, so the end of EVERY sector can be
            // 0xFF padding, not only the end of the table: go on with the next sector.
            linearOffset = (uint32_t)((linearOffset / kSectorSize + 1) * kSectorSize);
            continue;
        }
        if ((uint64_t)linearOffset + 14 + nameLength > tableSize) break;

        const std::string entryName = ToUpper(std::string(reinterpret_cast<char*>(&table[linearOffset + 14]), nameLength));
        if (target == entryName)
        {
            outEntry.startSector = startSector;
            outEntry.fileSize = fileSize;
            outEntry.isDirectory = (attributes & 0x10) != 0;
            return true;
        }

        linearOffset += 14 + nameLength;
        linearOffset = (linearOffset + 3) & ~3u; // 4-byte alignment between entries
    }

    return false;
}

bool XdvdfsImage::ResolvePath(const std::string& path, XdvdfsEntry& outEntry)
{
    std::vector<std::string> parts = SplitPath(path);
    if (parts.empty())
    {
        return false;
    }

    uint32_t tableSector = rootSector_;
    uint32_t tableSize = rootSize_;
    XdvdfsEntry current{};

    for (size_t i = 0; i < parts.size(); i++)
    {
        if (!SearchDirectory(tableSector, tableSize, parts[i], current))
        {
            return false;
        }

        if (i + 1 < parts.size())
        {
            if (!current.isDirectory)
            {
                return false; // path continues past a plain file
            }
            tableSector = current.startSector;
            tableSize = current.fileSize;
        }
    }

    outEntry = current;
    return true;
}

void XdvdfsImage::ReadBytes(const XdvdfsEntry& entry, uint64_t offsetInFile, uint32_t length, uint8_t* dest)
{
    std::lock_guard<std::mutex> lock(fileMutex_);
    file_.seekg((std::streamoff)((uint64_t)entry.startSector * kSectorSize + offsetInFile));
    file_.read(reinterpret_cast<char*>(dest), length);
}
