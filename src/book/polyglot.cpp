/*
  Stockfish, a UCI chess playing engine derived from Glaurung 2.1
  Copyright (C) 2004-2026 The Stockfish developers (see AUTHORS file)

  Stockfish is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.

  Stockfish is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
  GNU General Public License for more details.

  You should have received a copy of the GNU General Public License
  along with this program.  If not, see <http://www.gnu.org/licenses/>.
*/

// Restore Revolution's historical Polyglot reader against the current Position API.
#include "book.h"
#include "polyglot_randoms.h"

#include <algorithm>
#include <array>
#include <fstream>
#include <iostream>
#include <limits>
#include <random>
#include <vector>

#include "../attacks.h"
#include "../misc.h"
#include "../movegen.h"
#include "../position.h"
#include "../uci.h"

namespace Stockfish::Book {
namespace {

constexpr std::streamoff EntrySize = 16;
using Entry = std::array<unsigned char, EntrySize>;

Key read_be(const unsigned char* bytes, std::size_t count) {
    Key value = 0;
    for (std::size_t i = 0; i < count; ++i)
        value = (value << 8) | bytes[i];
    return value;
}

Key polyglot_key(const Position& pos, Square extraEp) {
    Key key = 0;
    Bitboard pieces = pos.pieces();
    while (pieces)
    {
        const Square sq = pop_lsb(pieces);
        const Piece pc = pos.piece_on(sq);
        key ^= PolyglotRandoms[64 * (2 * (type_of(pc) - 1) + (color_of(pc) == WHITE)) + sq];
    }
    if (pos.can_castle(WHITE_OO))
        key ^= PolyglotRandoms[768];
    if (pos.can_castle(WHITE_OOO))
        key ^= PolyglotRandoms[769];
    if (pos.can_castle(BLACK_OO))
        key ^= PolyglotRandoms[770];
    if (pos.can_castle(BLACK_OOO))
        key ^= PolyglotRandoms[771];
    // Polyglot hashes geometrically possible en passant, including pinned pawns.
    const Square ep = pos.ep_square() != SQ_NONE ? pos.ep_square() : extraEp;
    const Color us = pos.side_to_move();
    if (ep != SQ_NONE && (Attacks::attacks_bb(PAWN, ep, ~us) & pos.pieces(us, PAWN)))
        key ^= PolyglotRandoms[772 + file_of(ep)];
    if (us == WHITE)
        key ^= PolyglotRandoms[780];
    return key;
}

bool valid_encoding(u16 raw) {
    return !(raw & 0x8000) && ((raw >> 12) & 7) <= 4
        && ((raw >> 6) & 63) != (raw & 63);
}

u16 encode_move(Move move) {
    // Polyglot uses king-to-rook castling and no special move flags.
    const int promotion = move.type_of() == PROMOTION ? move.promotion_type() - KNIGHT + 1 : 0;
    return u16((promotion << 12) | (int(move.from_sq()) << 6) | int(move.to_sq()));
}

struct Candidate {
    Move move;
    u16 weight;
};

class PolyglotBook final : public Book {
   public:
    std::string type() const override { return "BIN"; }
    void set_ep_square(Square ep) override { extraEp_ = ep; }
    LoadStats load_stats() const override { return stats_; }

    void close() override {
        file_.close();
        file_.clear();
        entries_ = 0;
        stats_ = {};
    }

    bool open(const std::string& filename) override {
        close();
        file_.open(path_from_utf8(filename), std::ios::binary | std::ios::ate);
        if (!file_)
            return false;
        const std::streamoff length = file_.tellg();
        if (length <= 0 || length % EntrySize)
        {
            close();
            return false;
        }
        entries_ = length / EntrySize;
        file_.seekg(0);
        // Validate record boundaries and key ordering before binary search. Stream
        // the file rather than allocating its full size; books can be very large.
        Key previous = 0;
        for (std::streamoff i = 0; i < entries_; ++i)
        {
            Entry entry{};
            if (!file_.read(reinterpret_cast<char*>(entry.data()), EntrySize))
            {
                close();
                return false;
            }
            const Key key = read_be(entry.data(), 8);
            if (i && key < previous)
            {
                close();
                return false;
            }
            previous = key;
            if (stats_.totalMoves < std::numeric_limits<int>::max())
                ++stats_.totalMoves;
            if (valid_encoding(u16(read_be(entry.data() + 8, 2)))
                && read_be(entry.data() + 10, 2)
                && stats_.validMoves < std::numeric_limits<int>::max())
                ++stats_.validMoves;
        }
        return true;
    }

    Move probe(const Position& pos, std::size_t width, bool) const override {
        const auto candidates = get_moves(pos);
        const std::size_t count = std::min(width, candidates.size());
        if (!count)
            return Move::none();
        if (count == 1)
            return candidates.front().move;
        static thread_local std::mt19937 rng(static_cast<unsigned>(now()));
        return candidates[std::uniform_int_distribution<std::size_t>(0, count - 1)(rng)].move;
    }

    void show_moves(const Position& pos) const override {
        const auto candidates = get_moves(pos);
        if (candidates.empty())
            std::cout << "No moves found for this position\n";
        for (std::size_t i = 0; i < candidates.size(); ++i)
            std::cout << i + 1 << ": " << UCIEngine::move(candidates[i].move, pos.is_chess960())
                      << ", count: " << candidates[i].weight << '\n';
    }

   private:
    bool read_entry(std::streamoff index, Entry& entry) const {
        if (index < 0 || index >= entries_)
            return false;
        file_.clear();
        file_.seekg(index * EntrySize);
        return bool(file_.read(reinterpret_cast<char*>(entry.data()), EntrySize));
    }

    std::vector<Candidate> get_moves(const Position& pos) const {
        std::vector<Candidate> result;
        if (!entries_)
            return result;
        const Key key = polyglot_key(pos, extraEp_);
        std::streamoff low = 0, high = entries_;
        Entry entry{};
        while (low < high)
        {
            const std::streamoff mid = low + (high - low) / 2;
            if (!read_entry(mid, entry))
                return {};
            if (read_be(entry.data(), 8) < key)
                low = mid + 1;
            else
                high = mid;
        }
        const MoveList<ALL> legal(pos);
        for (std::streamoff i = low; i < entries_; ++i)
        {
            if (!read_entry(i, entry))
                return {};
            if (read_be(entry.data(), 8) != key)
                break;
            const u16 raw = u16(read_be(entry.data() + 8, 2));
            const u16 weight = u16(read_be(entry.data() + 10, 2));
            if (!weight || !valid_encoding(raw))
                continue;
            for (const Move move : legal)
                if (encode_move(move) == raw)
                {
                    result.push_back({move, weight});
                    break;
                }
        }
        std::stable_sort(result.begin(), result.end(), [](const Candidate& a, const Candidate& b) {
            return a.weight > b.weight;
        });
        return result;
    }

    mutable std::ifstream file_;
    std::streamoff entries_ = 0;
    LoadStats stats_{};
    Square extraEp_ = SQ_NONE;
};

}  // namespace

std::unique_ptr<Book> make_polyglot_book() { return std::make_unique<PolyglotBook>(); }

}  // namespace Stockfish::Book
