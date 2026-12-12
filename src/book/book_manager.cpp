/*
  Stockfish, a UCI chess playing engine derived from Glaurung 2.1
  Copyright (C) 2004-2025 The Stockfish developers (see AUTHORS file)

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

#include "book_manager.h"

#include <algorithm>
#include <cctype>
#include <iostream>

#include "book_utils.h"
#include "../misc.h"
#include "../position.h"
#include "../ucioption.h"

namespace Stockfish {

BookManager::BookManager() = default;

void BookManager::init(const OptionsMap& options, const std::filesystem::path& base) {
    for (std::size_t index = 0; index < books_.size(); ++index)
        init(index, options, base);
}

void BookManager::init(std::size_t index, const OptionsMap& options,
                       const std::filesystem::path& base) {
    if (index >= books_.size())
        return;
    books_[index].reset();
    const auto filenameKey = Book::format_option_key("CTG/BIN Book %d File", int(index + 1));
    const std::string filename = options.count(filenameKey) ? std::string(options[filenameKey]) : "";
    if (!filename.empty())
    {
        auto path = path_from_utf8(filename);
        if (path.is_relative())
            path = base / path;
        auto extension = path.extension().u8string();
        std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char ch) {
            return static_cast<char>(std::tolower(ch));
        });
        if (extension == ".bin")
        {
            auto candidate = Book::make_polyglot_book();
            candidate->set_ep_square(ep_);
            if (candidate->open(path.u8string()))
            {
                books_[index] = std::move(candidate);
                sync_cout << "info string BIN Book [" << filename << "] opened successfully" << sync_endl;
            }
            else
                sync_cout << "info string Could not open BIN book: " << filename << sync_endl;
        }
        else
            sync_cout << "info string No reader available for book: " << filename << sync_endl;
    }

    bool requested = false;
    for (std::size_t i = 0; i < books_.size(); ++i)
    {
        const auto key = Book::format_option_key("CTG/BIN Book %d File", int(i + 1));
        requested |= options.count(key) && !std::string(options[key]).empty();
    }
    fallback_active_ = requested && std::none_of(books_.begin(), books_.end(), [](const auto& book) {
        return bool(book);
    });
}

void BookManager::set_ep_square(Square ep) {
    ep_ = ep;
    for (const auto& book : books_)
        if (book)
            book->set_ep_square(ep);
}

Move BookManager::probe(const Position& pos, const OptionsMap& options) const {
    // BIN before other book types, preserving slot order within each type.
    for (const bool bin : {true, false})
        for (std::size_t index = 0; index < books_.size(); ++index)
        {
            if (!books_[index] || (books_[index]->type() == "BIN") != bin)
                continue;
            const auto depthKey = Book::format_option_key("Book %d Depth", int(index + 1));
            if (options.count(depthKey) && pos.game_ply() >= int(options[depthKey]))
                continue;
            const auto widthKey = Book::format_option_key("Book %d Width", int(index + 1));
            const auto onlyGreenKey = Book::format_option_key("(CTG) Book %d Only Green", int(index + 1));
            const std::size_t width = options.count(widthKey) ? std::size_t(int(options[widthKey])) : 1;
            const bool onlyGreen = !bin && options.count(onlyGreenKey) && bool(int(options[onlyGreenKey]));
            const Move move = books_[index]->probe(pos, width, onlyGreen);
            if (move != Move::none())
                return move;
        }
    return Move::none();
}

void BookManager::show_moves(const Position& pos, const OptionsMap& options, bool polyglotOnly) const {
    std::cout << pos << '\n';
    bool found = false;
    for (std::size_t index = 0; index < books_.size(); ++index)
    {
        const auto& book = books_[index];
        if (!book || (polyglotOnly && book->type() != "BIN"))
            continue;
        found = true;
        const auto key = Book::format_option_key("CTG/BIN Book %d File", int(index + 1));
        std::cout << (polyglotOnly ? "Polyglot book " : "Book ") << index + 1 << ": "
                  << (options.count(key) ? std::string(options[key]) : "") << '\n';
        if (!polyglotOnly)
        {
            const auto stats = book->load_stats();
            std::cout << "  Load stats: valid entries " << stats.validMoves
                      << ", total entries " << stats.totalMoves << '\n';
        }
        book->show_moves(pos);
    }
    if (!found)
        std::cout << (polyglotOnly ? "No Polyglot books loaded" : "No books loaded") << '\n';
    if (fallback_active_)
        std::cout << "Live book fallback active\n";
    std::cout << std::flush;
}

void BookManager::set_book_for_testing(std::size_t index, Book::Book* book) {
    if (index >= books_.size())
        return;

    books_[index].reset(book);
}

}
