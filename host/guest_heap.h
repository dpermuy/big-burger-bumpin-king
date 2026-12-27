#pragma once
#include <algorithm>
#include <cstdint>
#include <iterator>
#include <map>

// First-fit allocator for one range of guest addresses. It only keeps track
// of addresses and never touches the memory. Not thread safe.
class GuestHeap
{
public:
    // Every allocation is followed by an unused gap. Real file streaming code
    // writes a few bytes past the end of its buffer (Finding 45).
    static constexpr uint32_t kGap = 0x1000;

    GuestHeap(uint32_t start, uint32_t end) { free_[start] = end - start; }

    // alignment must be a power of two. Returns 0 when nothing fits.
    uint32_t Allocate(uint32_t size, uint32_t alignment = 0x1000)
    {
        for (auto it = free_.begin(); it != free_.end(); ++it)
        {
            uint64_t blockStart = it->first;
            uint64_t blockEnd = blockStart + it->second;
            uint64_t address = (blockStart + alignment - 1) & ~uint64_t(alignment - 1);
            uint64_t end = address + size + kGap;
            if (end > blockEnd)
            {
                continue;
            }
            free_.erase(it);
            if (address > blockStart) free_[uint32_t(blockStart)] = uint32_t(address - blockStart);
            if (blockEnd > end) free_[uint32_t(end)] = uint32_t(blockEnd - end);
            used_[uint32_t(address)] = size;
            return uint32_t(address);
        }
        return 0;
    }

    // Returns the size of the released allocation, or 0 when `address` is not
    // the start of one.
    uint32_t Free(uint32_t address)
    {
        auto it = used_.find(address);
        if (it == used_.end())
        {
            return 0;
        }
        uint32_t size = it->second;
        used_.erase(it);

        auto block = free_.emplace(address, size + kGap).first;
        auto next = std::next(block);
        if (next != free_.end() && block->first + block->second == next->first)
        {
            block->second += next->second;
            free_.erase(next);
        }
        if (block != free_.begin())
        {
            auto previous = std::prev(block);
            if (previous->first + previous->second == block->first)
            {
                previous->second += block->second;
                free_.erase(block);
            }
        }
        return size;
    }

private:
    std::map<uint32_t, uint32_t> free_; // start -> size, never adjacent
    std::map<uint32_t, uint32_t> used_; // start -> size without the gap
};
