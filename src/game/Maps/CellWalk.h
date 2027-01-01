// How a band slot walks a continent's marked cells (pure; used by Map::UpdateActiveCellsCallback). Tested by
// tools/cell_walk/test_cell_walk.cpp: cl /EHsc /O2 /std:c++17 /Isrc/game/Maps tools/cell_walk/test_cell_walk.cpp
#pragma once

#include <algorithm>
#include <atomic>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <cstring>
#ifdef _MSC_VER
#include <intrin.h>
#endif

namespace CellWalk
{
// The rows one slot visits in one step. A map's rows are cut into bands of bandRows rows; step 0 updates the even bands,
// step 1 the odd ones, so two bands of one step always have a whole band between them, whoever updates them.
// - next null: every slot has fixed bands, 2 * slot + step and then every 2 * slots-th;
// - next set: the slot takes the step's next band from that counter, which the step's slots share and which starts at 0.
class BandRows
{
public:
    BandRows(std::uint32_t mapRows, std::uint32_t bandRows, std::uint32_t slot, std::uint32_t slots, std::uint32_t step,
        std::atomic<std::uint32_t>* next)
        : m_mapRows(mapRows), m_bandRows(bandRows), m_step(step), m_stride(2 * slots), m_next(next), m_fixed(2 * slot + step)
    {
    }

    bool Next()
    {
        m_first = false;
        if (m_row + 1 < m_end)
        {
            ++m_row;
            return true;
        }
        std::uint32_t band = m_fixed;
        if (m_next)
            band = 2 * m_next->fetch_add(1, std::memory_order_relaxed) + m_step;
        else
            m_fixed += m_stride;
        if (band >= (m_mapRows + m_bandRows - 1) / m_bandRows)
        {
            m_end = 0;
            return false;
        }
        m_row = band * m_bandRows;
        m_end = std::min(m_row + m_bandRows, m_mapRows);
        m_first = true;
        return true;
    }

    std::uint32_t Row() const { return m_row; }
    bool FirstOfBand() const { return m_first; }

private:
    std::uint32_t const m_mapRows;
    std::uint32_t const m_bandRows;
    std::uint32_t const m_step;
    std::uint32_t const m_stride;
    std::atomic<std::uint32_t>* const m_next;
    std::uint32_t m_fixed;
    std::uint32_t m_row = 0;
    std::uint32_t m_end = 0;
    bool m_first = false;
};

inline std::uint32_t LowestBit(std::uint64_t word) // word is not 0
{
#ifdef _MSC_VER
    unsigned long bit;
    _BitScanForward64(&bit, word);
    return bit;
#else
    return std::uint32_t(__builtin_ctzll(word));
#endif
}

// The marked cells of one row, lowest x first, into out (room for RowCells). Returns how many. One test per cell.
template<std::size_t RowCells, std::size_t Bits>
std::uint32_t MarkedInRowByCell(std::bitset<Bits> const& marks, std::uint32_t row, std::uint16_t* out)
{
    std::uint32_t count = 0;
    std::size_t const first = std::size_t(row) * RowCells;
    for (std::size_t x = 0; x < RowCells; ++x)
        if (marks.test(first + x))
            out[count++] = std::uint16_t(x);
    return count;
}

// The same list from the row's 64-cell words: an empty stretch costs one test per 64 cells. The marks stay a
// std::bitset, so marking and clearing cost what they did; it gives no access to its words, hence the copy of the row
// (128 bytes for a map's 1024 cells). Only right where RowWordsReadable().
template<std::size_t RowCells, std::size_t Bits>
std::uint32_t MarkedInRow(std::bitset<Bits> const& marks, std::uint32_t row, std::uint16_t* out)
{
    static_assert(RowCells % 64 == 0 && Bits % RowCells == 0, "rows of whole words");
    static_assert(sizeof(std::bitset<Bits>) * 8 == Bits, "the bitset holds its bits and nothing else");
    std::uint64_t words[RowCells / 64];
    std::memcpy(words, reinterpret_cast<unsigned char const*>(&marks) + std::size_t(row) * (RowCells / 8), sizeof(words));
    std::uint32_t count = 0;
    for (std::size_t w = 0; w < RowCells / 64; ++w)
        for (std::uint64_t word = words[w]; word; word &= word - 1)
            out[count++] = std::uint16_t(w * 64 + LowestBit(word));
    return count;
}

// Whether this build's std::bitset keeps bit i at bit i % 64 of word i / 64 (the standard leaves it open; the common
// libraries do). Worked out once.
inline bool RowWordsReadable()
{
    static bool const readable = []
    {
        std::bitset<256> marks;
        for (std::size_t bit : { 128, 129, 135, 136, 191, 192, 255 })
            marks.set(bit);
        std::uint16_t byWord[128], byCell[128];
        std::uint32_t const count = MarkedInRow<128>(marks, 1, byWord);
        return count == 7 && MarkedInRowByCell<128>(marks, 1, byCell) == count && std::equal(byWord, byWord + count, byCell) &&
            MarkedInRow<128>(marks, 0, byWord) == 0;
    }();
    return readable;
}
}
