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

#include "engine.h"

#include <algorithm>
#include <cassert>
#include <filesystem>
#include <iosfwd>
#include <memory>
#include <ostream>
#include <sstream>
#include <string_view>
#include <utility>
#include <vector>

#include "evaluate.h"
#include "experience.h"
#include "misc.h"
#include "nnue/network.h"
#include "nnue/nnue_common.h"
#include "nnue/nnue_misc.h"
#include "numa.h"
#include "perft.h"
#include "position.h"
#include "search.h"
#include "shm.h"
#include "syzygy/tbprobe.h"
#include "types.h"
#include "uci.h"
#include "ucioption.h"

namespace Stockfish {

namespace NN = Eval::NNUE;

constexpr auto StartFEN   = "rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1";
int            MaxThreads = std::max(1024, 4 * int(get_hardware_concurrency()));

// The default configuration will attempt to group L3 domains up to 32 threads.
// This size was found to be a good balance between the Elo gain of increased
// history sharing and the speed loss from more cross-cache accesses (see
// PR#6526). The user can always explicitly override this behavior.
constexpr NumaAutoPolicy DefaultNumaPolicy = BundledL3Policy{32};

namespace {

LargePagePtr<NN::ActiveNetwork> make_default_big_network(
  const std::filesystem::path& binaryDirectory, NN::EvalFile& networkFile) {
    auto network = make_unique_large_page<NN::ActiveNetwork>(NN::EmbeddedNNUEType::BIG);

    network->load(binaryDirectory, std::filesystem::path{}, networkFile);
    return network;
}

}  // namespace

Engine::Engine(std::optional<std::filesystem::path> path) :
    binaryDirectory(path ? CommandLine::get_binary_directory(*path) : std::filesystem::path{}),
    numaContext(NumaConfig::from_system(DefaultNumaPolicy)),
    threads(),
    networkFile{EvalFileDefaultName, std::nullopt},
    networks(load_default_network()) {

    pos.set(StartFEN, false);

    options.add(  //
      "Debug Log File", Option("", [](const Option& o) {
          start_logger(path_from_utf8(std::string(o)));
          return std::nullopt;
      }));

    options.add(  //
      "NumaPolicy", Option("auto", [this](const Option& o) {
          set_numa_config_from_option(o);
          return numa_config_information_as_string() + "\n"
               + thread_allocation_information_as_string();
      }));

    options.add(  //
      "Threads", Option(1, 1, MaxThreads, [this](const Option& o) {
          if (dirty || threads.num_threads() != usize(o))
              resize_threads();
          return thread_allocation_information_as_string();
      }));

    options.add(  //
      "Hash", Option(16, 1, MaxHashMB, [this](const Option& o) {
          if (dirty || tt.size() != usize(o))
              set_tt_size(o);
          return std::nullopt;
      }));

    options.add(  //
      "Clear Hash", Option([this](const Option&) {
          search_clear();
          return std::nullopt;
      }));

    options.add(  //
      "Ponder", Option(false));

    options.add(  //
      "MultiPV", Option(1, 1, MAX_MOVES));


    options.add("Skill Level", Option(20, 0, 20));

    options.add("Move Overhead", Option(10, 0, 5000));

    options.add("nodestime", Option(0, 0, 10000));

    options.add("UCI_Chess960", Option(false));

    options.add("UCI_LimitStrength", Option(false));

    options.add("UCI_Elo",
                Option(Stockfish::Search::Skill::LowestElo, Stockfish::Search::Skill::LowestElo,
                       Stockfish::Search::Skill::HighestElo));

    options.add("UCI_ShowWDL", Option(false));

    options.add(  //
      "SyzygyPath", Option("", [](const Option& o) {
          Tablebases::init(o);
          return std::nullopt;
      }));

    options.add("SyzygyProbeDepth", Option(1, 1, 100));

    options.add("Syzygy50MoveRule", Option(true));

    options.add("SyzygyProbeLimit", Option(7, 0, 7));

    options.add("CTG/BIN Book 1 File", Option("", [this](const Option&) {
                    bookManager.init(0, options, binaryDirectory);
                    return std::nullopt;
                }));
    options.add("Book 1 Depth", Option(0, 0, 255));
    options.add("Book 1 Width", Option(1, 1, 100));
    options.add("(CTG) Book 1 Only Green", Option(false));
    options.add("CTG/BIN Book 2 File", Option("", [this](const Option&) {
                    bookManager.init(1, options, binaryDirectory);
                    return std::nullopt;
                }));
    options.add("Book 2 Depth", Option(0, 0, 255));
    options.add("Book 2 Width", Option(1, 1, 100));
    options.add("(CTG) Book 2 Only Green", Option(false));

    options.add("Experience Enabled", Option(true, [this](const Option&) {
                    return Experience::update_settings(options);
                }));
    options.add("Experience File", Option("experience.exp", [this](const Option&) {
                    return Experience::update_settings(options);
                }));
    options.add("Experience Readonly", Option(false, [this](const Option&) {
                    return Experience::update_settings(options);
                }));
    options.add("Experience Book", Option(false, [this](const Option&) {
                    return Experience::update_settings(options);
                }));
    options.add("Experience Book Width", Option(1, 1, 20, [this](const Option&) {
                    return Experience::update_settings(options);
                }));
    options.add("Experience Book Eval Importance", Option(5, 0, 10, [this](const Option&) {
                    return Experience::update_settings(options);
                }));
    options.add("Experience Book Min Depth", Option(27, 4, 64, [this](const Option&) {
                    return Experience::update_settings(options);
                }));
    options.add("Experience Book Max Moves", Option(16, 1, 100, [this](const Option&) {
                    return Experience::update_settings(options);
                }));

    options.add(  //
      "EvalFile", Option(EvalFileDefaultName, [this](const Option& o) {
          load_big_network(path_from_utf8(std::string(o)));
          return std::nullopt;
      }));

    resize_threads();
    dirty = false;
    bookManager.init(options, binaryDirectory);
    Experience::update_settings(options);
}

u64 Engine::perft(const std::string& fen, Depth depth, bool isChess960) {
    verify_networks();

    return Benchmark::perft(fen, depth, isChess960);
}

void Engine::go(Search::LimitsType& limits) {
    dirty = true;
    assert(limits.perft == 0);
    verify_networks();

    if (!limits.perft && !limits.ponderMode && !limits.infinite && !limits.mate
        && limits.searchmoves.empty())
    {
        const Move bookMove = bookManager.probe(pos, options);
        if (bookMove != Move::none())
        {
            const auto uciMove = UCIEngine::move(bookMove, pos.is_chess960());
            sync_cout << "info string Book move: " << uciMove << sync_endl;
            sync_cout << "bestmove " << uciMove << sync_endl;
            return;
        }
    }

    threads.start_thinking(options, pos, limits);
}
void Engine::stop() { threads.stop = true; }

void Engine::search_clear() {
    wait_for_search_finished();

    // TODO: does not work with multiple instances
    Tablebases::init(options["SyzygyPath"]);  // Free mapped files

    if (!dirty)
        return;

    tt.clear(threads);  // initializes TT
    threads.clear();    // initializes histories

    dirty = false;
}

void Engine::set_on_update_no_moves(std::function<void(const Engine::InfoShort&)>&& f) {
    updateContext.onUpdateNoMoves = std::move(f);
}

void Engine::set_on_update_full(std::function<void(const Engine::InfoFull&)>&& f) {
    updateContext.onUpdateFull = std::move(f);
}

void Engine::set_on_iter(std::function<void(const Engine::InfoIter&)>&& f) {
    updateContext.onIter = std::move(f);
}

void Engine::set_on_bestmove(std::function<void(std::string_view, std::string_view)>&& f) {
    updateContext.onBestmove = std::move(f);
}

void Engine::set_on_start(std::function<void()>&& f) { updateContext.onStart = std::move(f); }

void Engine::set_on_verify_networks(std::function<void(std::string_view)>&& f) {
    onVerifyNetwork = std::move(f);
}

void Engine::set_on_verify_network(std::function<void(std::string_view)>&& f) {
    set_on_verify_networks(std::move(f));
}

void Engine::wait_for_search_finished() const { threads.main_thread()->wait_for_search_finished(); }

void Engine::set_position(const std::string& fen, const std::vector<std::string>& moves) {
    pos.set(fen, options["UCI_Chess960"]);
    Square bookEp = pos.ep_square();

    for (const auto& move : moves)
    {
        auto m = UCIEngine::to_move(pos, move);

        if (m == Move::none())
            break;

        // Keep Polyglot's geometric en passant square independently of engine Zobrist.
        bookEp = SQ_NONE;
        if (type_of(pos.moved_piece(m)) == PAWN
            && (int(m.to_sq()) - int(m.from_sq()) == 16
                || int(m.from_sq()) - int(m.to_sq()) == 16))
            bookEp = Square((int(m.to_sq()) + int(m.from_sq())) / 2);
        pos.do_move(m);
    }
    bookManager.set_ep_square(bookEp);
}

// modifiers

bool Engine::set_numa_config_from_option(const std::string& o) {
    if (o == "auto" || o == "system")
        numaContext.set_numa_config(NumaConfig::from_system(DefaultNumaPolicy));
    else if (o == "hardware")
        // Don't respect affinity set in the system.
        numaContext.set_numa_config(NumaConfig::from_system(DefaultNumaPolicy, false));
    else if (o == "none")
        numaContext.set_numa_config(NumaConfig{});
    else
    {
        auto config = NumaConfig::from_string(o);
        if (!config)
            return false;
        numaContext.set_numa_config(std::move(*config));
    }

    // Force reallocation of threads in case affinities need to change.
    resize_threads();
    threads.ensure_network_replicated();
    return true;
}

void Engine::resize_threads() {
    threads.wait_for_search_finished();
    threads.set(numaContext.get_numa_config(), {options, threads, tt, sharedHists, networks},
                updateContext);

    // Reallocate the hash with the new threadpool size
    set_tt_size(options["Hash"]);
    dirty = false;  // threads.set clears histories, set_tt_size clears tt
    threads.ensure_network_replicated();
}

void Engine::set_tt_size(usize mb) {
    wait_for_search_finished();
    tt.resize(mb, threads);
}

void Engine::set_ponderhit(bool b) { threads.main_manager()->ponder = b; }

// network related

void Engine::verify_networks() const {
    networks->verify(onVerifyNetwork, networkFile,
                     path_from_utf8(std::string(options["EvalFile"])));

    auto statuses = networks.get_status_and_errors();
    for (usize i = 0; i < statuses.size(); ++i)
    {
        const auto [status, error] = statuses[i];
        std::string message        = "Network replica " + std::to_string(i + 1) + ": ";
        if (status == SystemWideSharedConstantAllocationStatus::NoAllocation)
        {
            message += "No allocation.";
        }
        else if (status == SystemWideSharedConstantAllocationStatus::LocalMemory)
        {
            message += "Local memory.";
        }
        else if (status == SystemWideSharedConstantAllocationStatus::SharedMemory)
        {
            message += "Shared memory.";
        }
        else
        {
            message += "Unknown status.";
        }

        if (error.has_value())
        {
            message += " " + *error;
        }

        onVerifyNetwork(message);
    }
}

void Engine::verify_network() const {
    const auto report = onVerifyNetwork ? onVerifyNetwork : [](std::string_view) {};

    networks->verify(report, networkFile, path_from_utf8(std::string(options["EvalFile"])));

    auto statuses = networks.get_status_and_errors();

    for (usize i = 0; i < statuses.size(); ++i)
    {
        const auto [status, error] = statuses[i];

        std::string message = "Network replica " + std::to_string(i + 1) + ": ";

        if (status == SystemWideSharedConstantAllocationStatus::NoAllocation)
            message += "No allocation.";
        else if (status == SystemWideSharedConstantAllocationStatus::LocalMemory)
            message += "Local memory.";
        else if (status == SystemWideSharedConstantAllocationStatus::SharedMemory)
            message += "Shared memory.";
        else
            message += "Unknown status.";

        if (error.has_value())
            message += " " + *error;

        report(message);
    }
}

LazyNumaReplicatedSystemWide<NN::ActiveNetwork> Engine::load_default_network() {
    // The embedded network is determined by the executable, which the shared memory
    // is specific to. So the network is shared under its name and the engine version
    // instead of under a hash of its content. That allows loading it straight into the
    // shared memory, and not loading it at all if another process shares it already.
    if (NN::ActiveNetwork::has_embedded())
    {
        usize id = hash_string(EvalFileDefaultName);

        // Another version at the same path may store the network differently.
        hash_combine(id, hash_string(engine_version_info()));

#if defined(ARCH)
        // A universal binary holds several architectures, which store the network differently.
        hash_combine(id, hash_string(stringify(ARCH)));
#endif

        LazyNumaReplicatedSystemWide<NN::ActiveNetwork> embedded(
          numaContext, id, [](NN::ActiveNetwork& net) {
              NN::EvalFile file{EvalFileDefaultName, std::nullopt};
              net.load_internal(file);
              return file.current.has_value();
          });

        if (embedded.has_value())
        {
            networkFile.current = networkFile.defaultName;
            return embedded;
        }
    }

    return {numaContext, get_default_network()};
}

LargePagePtr<Eval::NNUE::ActiveNetwork> Engine::get_default_network() {
    return make_default_big_network(binaryDirectory, networkFile);
}

void Engine::load_network(const std::filesystem::path& file) { load_big_network(file); }

void Engine::load_big_network(const std::filesystem::path& file) {
    networks.modify_and_replicate([this, &file](NN::ActiveNetwork& network_) {
        network_.load(binaryDirectory, file, networkFile);
    });
    threads.clear();
    threads.ensure_network_replicated();
}

void Engine::save_network(const std::optional<std::filesystem::path>& file) {
    NN::ActiveNetwork::export_embedded(file);
}

// utility functions

void Engine::trace_eval() const {
    auto p = std::make_unique<Position>();
    p->set(pos.fen(), options["UCI_Chess960"]);

    verify_network();

    sync_cout << "\n" << Eval::trace(*p, *networks) << sync_endl;
}

const OptionsMap& Engine::get_options() const { return options; }
OptionsMap&       Engine::get_options() { return options; }

std::string Engine::fen() const { return pos.fen(); }

void Engine::flip() {
    pos.flip();
    bookManager.set_ep_square(pos.ep_square());
}

void Engine::show_book(bool polyglotOnly) const {
    bookManager.show_moves(pos, options, polyglotOnly);
}

std::string Engine::visualize() const {
    std::stringstream ss;
    ss << pos;
    return ss.str();
}

int Engine::get_hashfull(int maxAge) const { return tt.hashfull(maxAge); }

std::vector<std::pair<usize, usize>> Engine::get_bound_thread_count_by_numa_node() const {
    auto                                   counts = threads.get_bound_thread_count_by_numa_node();
    const NumaConfig&                      cfg    = numaContext.get_numa_config();
    std::vector<std::pair<usize, usize>> ratios;
    NumaIndex                              n = 0;
    for (; n < counts.size(); ++n)
        ratios.emplace_back(counts[n], cfg.num_cpus_in_numa_node(n));
    if (!counts.empty())
        for (; n < cfg.num_numa_nodes(); ++n)
            ratios.emplace_back(0, cfg.num_cpus_in_numa_node(n));
    return ratios;
}

std::string Engine::get_numa_config_as_string() const {
    return numaContext.get_numa_config().to_string();
}

std::string Engine::numa_config_information_as_string() const {
    auto cfgStr = get_numa_config_as_string();
    return "Available processors: " + cfgStr;
}

std::string Engine::thread_binding_information_as_string() const {
    auto              boundThreadsByNode = get_bound_thread_count_by_numa_node();
    std::stringstream ss;
    if (boundThreadsByNode.empty())
        return ss.str();

    bool isFirst = true;

    for (auto&& [current, total] : boundThreadsByNode)
    {
        if (!isFirst)
            ss << ":";
        ss << current << "/" << total;
        isFirst = false;
    }

    return ss.str();
}

std::string Engine::thread_allocation_information_as_string() const {
    std::stringstream ss;

    usize threadsSize = threads.size();
    ss << "Using " << threadsSize << (threadsSize > 1 ? " threads" : " thread");

    auto boundThreadsByNodeStr = thread_binding_information_as_string();
    if (boundThreadsByNodeStr.empty())
        return ss.str();

    ss << " with NUMA node thread binding: ";
    ss << boundThreadsByNodeStr;

    return ss.str();
}
}
