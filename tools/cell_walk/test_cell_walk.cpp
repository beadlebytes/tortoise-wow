// CellWalk: every way to walk a map's marked cells visits the same cells, and the fixed bands in the same order as the
// loop before it; two bands of one step are always a whole band apart; then the time of both row readers.
//   cl /EHsc /O2 /std:c++17 /Isrc/game/Maps tools/cell_walk/test_cell_walk.cpp
#include "CellWalk.h"

#include <chrono>
#include <cstdio>
#include <memory>
#include <random>
#include <thread>
#include <vector>

static int g_fail = 0, g_checks = 0;
#define CHECK(x) do { ++g_checks; if (!(x)) { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); } } while (0)

static constexpr std::uint32_t SIDE = 1024;
typedef std::bitset<SIDE * SIDE> Marks;
typedef std::vector<std::uint32_t> Cells;

// Map::UpdateActiveCellsCallback's loop before CellWalk (core 4d4f6a037).
static Cells Before(Marks const& marks, int safe, std::uint32_t slot, std::uint32_t slots, std::uint32_t step)
{
    Cells out;
    slots *= 2;
    slot = 2 * slot + step;
    for (int y = 0; y < int(SIDE); ++y)
    {
        if ((y / safe) % slots != slot)
            continue;
        for (int x = 0; x < int(SIDE); ++x)
            if (marks.test(y * SIDE + x))
                out.push_back(y * SIDE + x);
    }
    return out;
}

static Cells Now(Marks const& marks, std::uint32_t safe, std::uint32_t slot, std::uint32_t slots, std::uint32_t step,
    std::atomic<std::uint32_t>* next, bool words, std::vector<std::uint32_t>* bands = nullptr)
{
    Cells out;
    std::uint16_t row[SIDE];
    CellWalk::BandRows rows(SIDE, safe, slot, slots, step, next);
    while (rows.Next())
    {
        if (bands && rows.FirstOfBand())
            bands->push_back(rows.Row() / safe);
        std::uint32_t const n = words ? CellWalk::MarkedInRow<SIDE>(marks, rows.Row(), row)
                                      : CellWalk::MarkedInRowByCell<SIDE>(marks, rows.Row(), row);
        for (std::uint32_t i = 0; i < n; ++i)
            out.push_back(rows.Row() * SIDE + row[i]);
    }
    return out;
}

int main()
{
    CHECK(CellWalk::RowWordsReadable());
    std::mt19937 rng(20270101);
    std::vector<std::unique_ptr<Marks>> maps;
    for (int kind = 0; kind < 6; ++kind) // 0 stays empty
    {
        maps.emplace_back(new Marks());
        Marks& m = *maps.back();
        if (kind == 1)
            m.set();
        else if (kind == 2) // corners and word edges
        {
            for (std::uint32_t y : { 0u, 1u, 18u, 19u, 511u, 1022u, 1023u })
                for (std::uint32_t x : { 0u, 63u, 64u, 127u, 128u, 960u, 1022u, 1023u })
                    m.set(y * SIDE + x);
        }
        else if (kind >= 3) // squares of cells, as the reaches mark them; kind 3 is about as full as a live continent
            for (int i = 0; i < (kind == 3 ? 250 : kind == 4 ? 20 : 3000); ++i)
            {
                std::uint32_t const side = 3 + rng() % (kind == 3 ? 6 : 13);
                std::uint32_t const x0 = rng() % (SIDE - 16), y0 = rng() % (SIDE - 16);
                for (std::uint32_t y = y0; y < y0 + side; ++y)
                    for (std::uint32_t x = x0; x < x0 + side; ++x)
                        m.set(y * SIDE + x);
            }
    }

    for (auto const& map : maps)
        for (std::uint32_t safe : { 1u, 7u, 19u, 33u, 512u, 1024u })
            for (std::uint32_t slots : { 1u, 4u, 8u })
            {
                std::vector<std::uint8_t> seen(SIDE * SIDE, 0);
                for (std::uint32_t step = 0; step < 2; ++step)
                {
                    for (std::uint32_t slot = 0; slot < slots; ++slot)
                    {
                        Cells const before = Before(*map, int(safe), slot, slots, step);
                        CHECK(Now(*map, safe, slot, slots, step, nullptr, false) == before);
                        CHECK(Now(*map, safe, slot, slots, step, nullptr, true) == before);
                    }
                    // Shared bands, on real threads; half of the slots read by words.
                    std::atomic<std::uint32_t> next{0};
                    std::vector<Cells> got(slots);
                    std::vector<std::vector<std::uint32_t>> bands(slots);
                    std::vector<std::thread> threads;
                    for (std::uint32_t slot = 0; slot < slots; ++slot)
                        threads.emplace_back([&, slot] { got[slot] = Now(*map, safe, slot, slots, step, &next, slot % 2 != 0, &bands[slot]); });
                    for (std::thread& t : threads)
                        t.join();
                    bool once = true, parity = true;
                    for (Cells const& cells : got)
                        for (std::uint32_t cell : cells)
                            once = once && !seen[cell]++;
                    std::uint32_t dealt = 0;
                    for (auto const& b : bands)
                        for (std::uint32_t band : b)
                        {
                            ++dealt;
                            parity = parity && band % 2 == step;
                        }
                    CHECK(once);
                    CHECK(parity);
                    std::uint32_t const all = (SIDE + safe - 1) / safe;
                    CHECK(dealt == (all + 1 - step) / 2);
                }
                bool all = true;
                for (std::uint32_t cell = 0; cell < SIDE * SIDE; ++cell)
                    all = all && (seen[cell] != 0) == map->test(cell);
                CHECK(all);
            }

    Marks const& usual = *maps[3];
    std::uint16_t row[SIDE];
    for (int words = 0; words < 2; ++words)
    {
        std::uint64_t sum = 0;
        auto const start = std::chrono::steady_clock::now();
        for (int pass = 0; pass < 200; ++pass)
            for (std::uint32_t y = 0; y < SIDE; ++y)
                sum += words ? CellWalk::MarkedInRow<SIDE>(usual, y, row) : CellWalk::MarkedInRowByCell<SIDE>(usual, y, row);
        double const us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count() / 200;
        std::printf("%s: %.0f us for a whole map, %llu cells marked\n", words ? "by words" : "by cells", us, (unsigned long long)(sum / 200));
    }
    std::printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail != 0;
}
