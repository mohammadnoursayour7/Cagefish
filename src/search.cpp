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

#include "search.h"

#include <algorithm>
#include <deque>
#include <vector>
#include <unordered_map>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <initializer_list>
#include <iostream>
#include <list>
#include <ratio>
#include <string>
#include <utility>

#include "bitboard.h"
#include "evaluate.h"
#include "history.h"
#include "misc.h"
#include "movegen.h"
#include "movepick.h"
#include "nnue/network.h"
#include "nnue/nnue_accumulator.h"
#include "position.h"
#include "syzygy/tbprobe.h"
#include "thread.h"
#include "timeman.h"
#include "tt.h"
#include "types.h"
#include "uci.h"
#include "ucioption.h"

namespace Stockfish {

static constexpr std::array<int, 16> lmrDivisor = {3637, 2787, 2761, 2939, 3171, 3347, 3147, 2762,
                                                   2772, 3106, 3107, 3060, 3112, 2991, 3090, 3542};

namespace TB = Tablebases;

void syzygy_extend_pv(const OptionsMap&            options,
                      const Search::LimitsType&    limits,
                      Stockfish::Position&         pos,
                      Stockfish::Search::RootMove& rootMove,
                      Value&                       v,
                      const usize                  multiPV);

using namespace Search;

namespace {

constexpr u64 NODES_LIMIT_OUTPUT = 10'000'000;

constexpr int SEARCHEDLIST_CAPACITY = 32;
using SearchedList                  = ValueList<Move, SEARCHEDLIST_CAPACITY>;

// (*Scalers):
// The values with Scaler asterisks have proven non-linear scaling.
// They are optimized to time controls of 180 + 1.8 and longer,
// so changing them or adding conditions that are similar requires
// tests at these types of time controls.

// (*Scaler) All tuned parameters at time controls shorter than
// optimized for require verifications at longer time controls.

int correction_value(const Worker& w, const Position& pos, const Stack* const ss) {
    const Color us     = pos.side_to_move();
    const auto  m      = (ss - 1)->currentMove;
    const auto& shared = w.sharedHistory;
    const int   pcv    = shared.pawn_correction_entry(pos)[us].pawn;
    const int   micv   = shared.minor_piece_correction_entry(pos)[us].minor;
    const int   wnpcv  = shared.nonpawn_correction_entry<WHITE>(pos)[us].nonPawnWhite;
    const int   bnpcv  = shared.nonpawn_correction_entry<BLACK>(pos)[us].nonPawnBlack;
    const int   cntcv =
      m.is_ok()
          ? 8761
            * ((*(ss - 2)->continuationCorrectionHistory)[pos.piece_on(m.to_sq())][m.to_sq()]
               + (*(ss - 4)->continuationCorrectionHistory)[pos.piece_on(m.to_sq())][m.to_sq()])
          : 64049;

    return 15341 * pcv + 10569 * micv + 12906 * (wnpcv + bnpcv) + cntcv;
}

// Add correctionHistory value to raw staticEval and guarantee evaluation
// does not hit the tablebase range.
Value to_corrected_static_eval(const Value v, const int cv) {
    return std::clamp(v + cv / 131072, VALUE_TB_LOSS_IN_MAX_PLY + 1, VALUE_TB_WIN_IN_MAX_PLY - 1);
}

void update_correction_history(const Position& pos,
                               Stack* const    ss,
                               Search::Worker& workerThread,
                               const int       bonus) {
    const Move  m  = (ss - 1)->currentMove;
    const Color us = pos.side_to_move();

    constexpr int nonPawnWeight = 186;
    auto&         shared        = workerThread.sharedHistory;

    shared.pawn_correction_entry(pos)[us].pawn << bonus;
    shared.minor_piece_correction_entry(pos)[us].minor << bonus * 150 / 128;
    shared.nonpawn_correction_entry<WHITE>(pos)[us].nonPawnWhite << bonus * nonPawnWeight / 128;
    shared.nonpawn_correction_entry<BLACK>(pos)[us].nonPawnBlack << bonus * nonPawnWeight / 128;

    if (m.is_ok())
    {
        const Square to = m.to_sq();
        const Piece  pc = pos.piece_on(to);
        (*(ss - 2)->continuationCorrectionHistory)[pc][to] << bonus * 130 / 128;
        (*(ss - 4)->continuationCorrectionHistory)[pc][to] << bonus * 70 / 128;
    }
}

// Add a small random component to draw evaluations to avoid 3-fold blindness
Value value_draw(usize nodes) { return VALUE_DRAW - 1 + Value(nodes & 0x2); }
Value value_to_tt(Value v, int ply);
Value value_from_tt(Value v, int ply, int r50c);
void  update_continuation_histories(Stack* ss, Piece pc, Square to, int bonus);
void  update_quiet_histories(
   const Position& pos, Stack* ss, Search::Worker& workerThread, Move move, int bonus);
void update_all_stats(const Position& pos,
                      Stack*          ss,
                      Search::Worker& workerThread,
                      Move            bestMove,
                      Square          prevSq,
                      SearchedList&   quietsSearched,
                      SearchedList&   capturesSearched,
                      Depth           depth,
                      Move            ttMove,
                      bool            PvNode);

// Detect shuffling moves in order to limit search explosions. This code was
// added in #6447 as non-regression, and so its parameters should not be tuned.
bool is_shuffling(Move move, Stack* const ss, const Position& pos) {
    if (pos.capture_stage(move) || pos.rule50_count() < 10)
        return false;
    if (pos.state()->pliesFromNull < 6 || ss->ply < 20)
        return false;
    return move.from_sq() == (ss - 2)->currentMove.to_sq()
        && (ss - 2)->currentMove.from_sq() == (ss - 4)->currentMove.to_sq();
}

}  // namespace

Search::Worker::Worker(SharedState&                    sharedState,
                       std::unique_ptr<ISearchManager> sm,
                       usize                           threadId,
                       usize                           numaThreadId,
                       usize                           numaTotalThreads,
                       NumaReplicatedAccessToken       token) :
    // Unpack the SharedState struct into member variables
    sharedHistory(sharedState.sharedHistories.at(token.get_numa_index())),
    continuationHistory(sharedHistory.continuationHistory()),
    threadIdx(threadId),
    numaThreadIdx(numaThreadId),
    numaTotal(numaTotalThreads),
    numaAccessToken(token),
    manager(std::move(sm)),
    options(sharedState.options),
    threads(sharedState.threads),
    tt(sharedState.tt),
    network(sharedState.network),
    refreshTable(network[token]) {
    clear();
}

void Search::Worker::ensure_network_replicated() {
    // Access once to force lazy initialization, avoiding initialization during search
    (void) (network[numaAccessToken]);
}

void Search::Worker::start_searching() {

    accumulatorStacks[accNo].reset();

    // Non-main threads go directly to iterative_deepening()
    if (!is_mainthread())
    {
        const bool helpers = limits.mate == 0 && rootMoves.size() > 1 && !tbConfig.rootInTB;
        cageHelper = helpers && int(options["Cage"]) && threadIdx + 1 == threads.size();
        rivalWide = int(options["RivalWide"]), rivalWidePly = int(options["RivalWidePly"]);
        // The last threads are the helpers: ..., second rival, first rival, cage
        const int fromEnd = int(threads.size()) - int(threadIdx) - int(options["Cage"]);
        rival = helpers && threads.size() > 2 && fromEnd >= 1 && fromEnd <= int(options["Rival"]) ? fromEnd : 0;
        skipped.clear();
        if (cageHelper)
            cage_thread();
        else
            iterative_deepening();
        return;
    }
    cageHelper = false, rival = 0;
    threads.cageBoard.clear();

    main_manager()->tm.init(limits, rootPos.side_to_move(), rootPos.game_ply(), options,
                            main_manager()->originalTimeAdjust);
    tt.new_search();
    main_manager()->updates.onStart();

    if (rootMoves.empty())
    {
        main_manager()->updates.onUpdateNoMoves(
          {0, {rootPos.checkers() ? -VALUE_MATE : VALUE_DRAW, rootPos}});
        main_manager()->updates.onBestmove(UCIEngine::move(Move::none()), "");
        return;
    }

    if (int(options["SaveMode"]))
    {
        save_search();
        threads.stop = true;
        return;
    }

    if (int(options["CageGoal"]) != 9999 || int(options["HoldMode"]))
    {
        cage_search();
        threads.stop = true;
        return;
    }

    // Main thread starts non-main threads, and begins own search
    threads.start_searching();
    bool uciPvSent = iterative_deepening();

    // When we reach the maximum depth, we can arrive here without a raise of
    // threads.stop. However, if we are pondering or in an infinite search,
    // the UCI protocol states that we shouldn't print the best move before the
    // GUI sends a "stop" or "ponderhit" command. We therefore simply wait here
    // until the GUI sends one of those commands.
    while (!threads.stop && (main_manager()->ponder || limits.infinite))
    {}

    // Stop the threads if not already stopped (also raise the stop if "ponderhit"
    // just reset threads.ponder).
    threads.stop = true;

    // Wait until all threads have finished
    threads.wait_for_search_finished();

    // When playing in 'nodes as time' mode, subtract the searched nodes from
    // the available ones before exiting.
    if (limits.npmsec)
        main_manager()->tm.advance_nodes_time(threads.nodes_searched()
                                              - limits.inc[rootPos.side_to_move()]);

    Worker* bestThread = this;
    Skill   skill =
      Skill(options["Skill Level"], options["UCI_LimitStrength"] ? int(options["UCI_Elo"]) : 0);

    if (!limits.depth && !skill.enabled())
        bestThread = threads.get_best_thread()->worker.get();

    if (int(options["Rival"]))
        for (auto&& th : threads)
            if (th->worker->rival)
                sync_cout << "info string rival" << th->worker->rival << " " << UCIEngine::move(th->worker->rootMoves[0].pv[0], false) << " score "
                          << UCIEngine::to_cp(th->worker->rootMoves[0].score == -VALUE_INFINITE ? VALUE_ZERO : th->worker->rootMoves[0].score, rootPos)
                          << " depth " << th->worker->rootDepth << " favourite "
                          << UCIEngine::move(bestThread->rootMoves[0].pv[0], false) << " score "
                          << UCIEngine::to_cp(bestThread->rootMoves[0].score, rootPos) << " depth " << bestThread->rootDepth << sync_endl;

    // The cage found something that Stockfish does not see?
    if (int(options["MultiPV"]) == 1 && threads.cageBoard.beats(bestThread->rootMoves[0].score, rootPos))
    {
        auto& found = threads.cageBoard;
        main_manager()->output_pv(*bestThread, threads, tt, bestThread->rootDepth);
        sync_cout << "info string Cagefish: Stockfish wanted "
                  << UCIEngine::move(bestThread->rootMoves[0].pv[0], rootPos.is_chess960()) << " with score "
                  << UCIEngine::to_cp(bestThread->rootMoves[0].score, rootPos) << sync_endl;
        main_manager()->bestPreviousScore        = bestThread->rootMoves[0].score;
        main_manager()->bestPreviousAverageScore = bestThread->rootMoves[0].averageScore;
        main_manager()->updates.onBestmove(UCIEngine::move(found.move, rootPos.is_chess960()), "");
        return;
    }

    main_manager()->bestPreviousScore        = bestThread->rootMoves[0].score;
    main_manager()->bestPreviousAverageScore = bestThread->rootMoves[0].averageScore;

    if (bestThread->rootMoves[0].pv.size() == 1
        && bestThread->rootMoves[0].extract_ponder_from_tt(tt, rootPos))
        uciPvSent = false;

    // Send PV info if it has changed since last output in iterative_deepening()
    if (!uciPvSent || bestThread != this)
        main_manager()->output_pv(*bestThread, threads, tt, bestThread->rootDepth);

    // In rare cases, output_pv() may change the ponder move through syzygy_extend_pv()
    std::string ponder;
    if (bestThread->rootMoves[0].pv.size() > 1)
        ponder = UCIEngine::move(bestThread->rootMoves[0].pv[1], rootPos.is_chess960());

    auto bestmove = UCIEngine::move(bestThread->rootMoves[0].pv[0], rootPos.is_chess960());
    main_manager()->updates.onBestmove(bestmove, ponder);
}

// ---------------------------------------------------------------------------
// Cagefish cage search (df-pn with mobility initialisation).
// phi/delta are seen from the side to move at a node: phi = cost to reach its
// own aim, delta = cost for the other side. "Aim" is score >= goal for the
// side that started the search, and stopping that for the defender. A node
// where the defender has few moves is cheap, so caged positions are followed
// deeply no matter how bad the material looks.
struct Search::Worker::CageTable {
    static constexpr u32 INF = 1u << 28;
    struct Entry {
        Key key;
        u32 phi, delta;
    };
    std::vector<Entry> e{usize(1) << 21};
    usize              seenMax = 600000;
    void clear() {
        std::fill(e.begin(), e.end(), Entry{0, 0, 0});
        seen.clear(), path.clear(), probes.clear(), held.clear();
        probeNodes = 0;
    }
    // Moves already generated for a position, so that coming back is free
    struct Kid {
        Move move;
        Key  key;
        bool end;  // no reply left, or only the kings
    };
    std::unordered_map<Key, std::vector<Kid>> seen;
    std::vector<Key>                          path;  // positions on the way here
    struct Probe {
        int visits = 0;
        int level[4] = {};  // next set size to try, per plan; 9 = this plan cannot work here
    };
    std::unordered_map<Key, Probe> probes;  // draw prover: what was tried where
    std::unordered_map<Key, Move>  held;    // draw prover: position is a draw, with the move
    u64                            probeNodes = 0;
    static Key  sided(Key k, bool ours) { return ours ? k ^ 0x9E3779B97F4A7C15ULL : k; }
    Entry* probe(Key k) {
        Entry* b = &e[(k & (e.size() - 1)) & ~usize(3)];
        for (int i = 0; i < 4; ++i)
            if (b[i].key == k)
                return b + i;
        return nullptr;
    }
    void store(Key k, u32 phi, u32 delta) {
        Entry* b = &e[(k & (e.size() - 1)) & ~usize(3)];
        Entry* r = b;
        for (int i = 0; i < 4; ++i)
        {
            if (b[i].key == k || b[i].key == 0)
            {
                r = b + i;
                break;
            }
            // Keep solved entries, replace the cheapest open one
            auto worth = [](const Entry& x) {
                return x.phi == 0 || x.delta == 0 ? INF : std::min(x.phi, x.delta);
            };
            if (worth(b[i]) < worth(*r))
                r = b + i;
        }
        *r = {k, phi, delta};
    }
};

void Search::Worker::read_cage_options() {
    co.hold = int(options["CageHold"]), co.depth = int(options["CageDepth"]), co.maxMoves = int(options["CageMaxMoves"]);
    co.maxKing = int(options["CageMaxKing"]), co.confirm = int(options["CageConfirm"]), co.eval = int(options["CageEval"]);
    co.own = int(options["CageOwn"]), co.king = int(options["CageKing"]), co.holdCost = int(options["CageHoldCost"]);
    co.safe = int(options["CageSafe"]), co.threat = int(options["CageThreat"]), co.eps = int(options["CageEps"]);
}

void Search::Worker::cage_visit(
  CageTable& t, Position& pos, Stack* ss, bool ours, u32 phiLimit, u32 deltaLimit) {

    constexpr u32 INF = CageTable::INF;
    const Key     key = CageTable::sided(pos.raw_key(), ours);

    if (cageGoal <= 0 && co.hold && hold_probe(t, pos, key, ours))
    {
        t.store(key, ours ? 0 : INF, ours ? INF : 0);
        return;
    }

    struct Child {
        Move move;
        Key  key;
        u32  phi, delta;  // from the child's side to move
        u32   cost() const { return delta == 0 || delta >= INF ? delta : std::min(INF - 1, u32(float(delta))); }
    };
    std::vector<Child> kids;
    StateInfo          st;

    auto known = t.seen.find(key);
    if (known != t.seen.end())
        for (const auto& k : known->second)
        {
            Child c{k.move, k.key, 1, 1};
            auto* h = t.probe(k.key);
            if (!k.end && std::find(t.path.begin(), t.path.end(), k.key) != t.path.end())
                h = nullptr;
            if (!h && !k.end && std::find(t.path.begin(), t.path.end(), k.key) != t.path.end())
            {
                const bool happy = (cageGoal <= 0) == !ours;  // repetition is a draw
                c.phi = happy ? 0 : INF, c.delta = happy ? INF : 0;
            }
            else if (h)
                c.phi = h->phi, c.delta = h->delta;
            // Too deep: same rule as for a position seen for the first time
            if (!k.end && c.phi && c.delta && ss->ply + 1 >= co.depth)
                c.phi = ours ? 0 : INF, c.delta = ours ? INF : 0;
            kids.push_back(c);
        }
    else
    for (const auto& m : MoveList<LEGAL>(pos))
    {
        const bool chk = pos.gives_check(m);
        do_move(pos, m, st, chk, nullptr);
        Child     c{m, CageTable::sided(pos.raw_key(), !ours), 1, 1};
        const int replies = int(MoveList<LEGAL>(pos).size());
        // Restricted lanes: our move must keep the enemy boxed in
        if (ours && replies)
        {
            if (replies > co.maxMoves)
            {
                undo_move(pos, m);
                continue;
            }
            if (co.maxKing < 9)
            {
                int          squares = 1;
                const Square ksq     = pos.square<KING>(pos.side_to_move());
                for (const auto& x : MoveList<LEGAL>(pos))
                    squares += x.from_sq() == ksq && x.type_of() != CASTLING;
                if (squares > co.maxKing)
                {
                    undo_move(pos, m);
                    continue;
                }
            }
        }
        // reached(x): x == true means the starting side has its goal here
        auto settle = [&](bool reached) {
            const bool moverHappy = reached == !ours;  // the mover in the child is ours when !ours
            c.phi   = moverHappy ? 0 : INF;
            c.delta = moverHappy ? INF : 0;
        };
        const bool end = !replies || pos.count<ALL_PIECES>() == 2;
        if (t.seen.size() < t.seenMax)
            t.seen[key].push_back({m, c.key, end});
        if (!replies)
            settle(pos.checkers() ? ours : cageGoal <= 0), t.store(c.key, c.phi, c.delta);
        else if (end)
            settle(cageGoal <= 0), t.store(c.key, c.phi, c.delta);
        else if (std::find(t.path.begin(), t.path.end(), c.key) != t.path.end())
            settle(cageGoal <= 0);
        else if (ss->ply + 1 >= co.depth)
            settle(false);
        else if (auto* h = t.probe(c.key))
            c.phi = h->phi, c.delta = h->delta;
        else
        {
            // First sight of this position: a quiet look by Stockfish
            const int   unit = std::max(1, UCIEngine::to_cp(Value(1000), pos));
            const Value lim  = Value(std::clamp(cageGoal * 1000 / unit, -8000, 8000));
            (ss + 1)->ply    = ss->ply + 1;
            if (!ours)
            {
                // Our turn in the child. Good enough already?
                Value v = qsearch<NonPV>(pos, ss + 1, lim - 1, lim);
                // Do not trust a first impression: confirm it with a short real search
                if (v >= lim)
                    v = std::min(v, search<NonPV>(pos, ss + 1, lim - 1, lim, co.confirm, false));
                if (v >= lim)
                    settle(true);
                else
                {
                    c.phi   = 1 + std::clamp(int(lim - v) * co.eval / 5000, 0, 6);
                    c.delta = 1 + replies / co.own;
                }
            }
            else
            {
                // Opponent's turn: the fewer replies, the closer we are
                int king = 0;
                const Square ksq = pos.square<KING>(pos.side_to_move());
                for (const auto& r : MoveList<LEGAL>(pos))
                    king += r.from_sq() == ksq;
                c.phi   = 1;
                c.delta = replies + king * co.king;
                if (cageGoal <= 0 && co.hold)
                {
                    // A position that we may be able to hold is worth a look, however many moves they have
                    if (hold_probe(t, pos, c.key, false))
                        settle(true);
                    else if (t.probes[c.key].level[2] == 1)
                        c.delta = std::min<u32>(c.delta, co.holdCost);
                }
                if (co.safe && replies <= co.safe)
                {
                    // Count only replies that do not lose at once
                    int       safe = 0;
                    StateInfo st2;
                    for (const auto& x : MoveList<LEGAL>(pos))
                    {
                        do_move(pos, x, st2, nullptr);
                        (ss + 2)->ply = ss->ply + 2;
                        bool lost;
                        if (!MoveList<LEGAL>(pos).size())
                            lost = !pos.checkers() && cageGoal <= 0;
                        else
                            lost = qsearch<NonPV>(pos, ss + 2, lim - 1, lim) >= lim;
                        safe += !lost;
                        undo_move(pos, x);
                    }
                    c.delta = std::max(1, safe);
                }
                if (co.threat && !pos.checkers())
                {
                    // Would we reach the goal if the opponent could pass?
                    StateInfo st2;
                    do_null_move(pos, st2, ss + 1);
                    (ss + 2)->ply = ss->ply + 2;
                    const bool threat = qsearch<NonPV>(pos, ss + 2, lim - 1, lim) >= lim;
                    undo_null_move(pos);
                    if (threat)
                        c.delta = std::max<u32>(1, c.delta * 100 / (100 + co.threat));
                }
            }
            t.store(c.key, c.phi, c.delta);
        }
        undo_move(pos, m);
        kids.push_back(c);
    }

    while (true)
    {
        // phi(n) = min delta(child), delta(n) = hardest child + number of other open children
        u32    phi = INF, second = INF, hard = 0, open = 0;
        Child* best = nullptr;
        for (auto& c : kids)
        {
            const u32 d = c.cost();
            if (d < phi)
                second = phi, phi = d, best = &c;
            else if (d < second)
                second = d;
            if (c.phi)
                ++open, hard = std::max(hard, c.phi);
        }
        u32 delta = hard >= INF ? INF : open ? hard + open - 1 : 0;
        if (phi == 0)
            delta = INF;
        if (delta == 0)
            phi = INF;
        if (phi >= phiLimit || delta >= deltaLimit || threads.stop || nodes >= cageLimit)
        {
            t.store(key, phi, delta);
            return;
        }
        u32 childDelta = std::min(phiLimit, second >= INF ? INF : second + 1 + second * co.eps / 100);
        if (childDelta < INF)
            childDelta = std::max(best->delta + 1, u32(float(childDelta)));
        const u32 childPhi =
          deltaLimit >= INF ? INF : deltaLimit - (open > 0 ? open - 1 : 0);
        do_move(pos, best->move, st, nullptr);
        (ss + 1)->ply = ss->ply + 1;
        t.path.push_back(key);
        cage_visit(t, pos, ss + 1, !ours, childPhi, childDelta);
        t.path.pop_back();
        undo_move(pos, best->move);
        if (auto* h = t.probe(best->key))
            best->phi = h->phi, best->delta = h->delta;
        else
            best->phi = std::min(best->phi * 2, INF - 1), best->delta = std::min(best->delta * 2, INF - 1);
    }
}

// ---------------------------------------------------------------------------
// Cagefish draw prover (after an idea of Heiner Marxen, 2002, widened).
// The holder must never lose. We look for a closed set of positions: in each one
// the holder has a move that stays in the set, and no move of the other side
// leaves it. Such a set is a proof of a draw, whatever the score says, because
// the holder can go round in it for ever. The holder gets only a few candidate
// moves per position; that can miss a draw but can never invent one.
struct Search::Worker::HoldGraph {
    enum : u8 { OPEN, SAFE, LOST };
    enum : u8 { INNER, MATE_BY_HOLDER, STALEMATE, BARE, JUDGED };
    struct Cand {
        Move move;
        Key  key;
        int  order;
        Key  setup;  // where the holder's men stand after the move
    };
    struct Node {
        std::string       fen;
        std::vector<int>  parents;
        std::vector<Cand> cand;  // holder's moves still to try, best last
        int               child = -1;
        Move              move  = Move::none();
        Key               setup = 0;
        u8                status = OPEN, leaf = INNER;
        bool              holder = false, expanded = false;
    };
    std::vector<Node>            n;
    std::unordered_map<Key, int> id;
    std::unordered_map<Key, int> liked;  // setups that keep working are used again

    static Key setup_of(const Position& p, Color us) {
        Key k = 0;
        for (PieceType t : {PAWN, KNIGHT, BISHOP, ROOK, QUEEN, KING})
            k = (k ^ Key(p.pieces(us, t))) * 0x9E3779B97F4A7C15ULL, k ^= k >> 31;
        return k;
    }
    int add(const Position& pos, Key k, bool holder) {
        auto [it, fresh] = id.try_emplace(k, int(n.size()));
        if (fresh)
        {
            n.emplace_back();
            n.back().fen    = pos.fen();
            n.back().holder = holder;
        }
        return it->second;
    }
};

// Returns the node count of the closed set (0 = none found). `best` is the holder's move.
int Search::Worker::hold_visit(HoldGraph& g, const Position& root, bool rootHolder, const HoldPlan& plan, Move& best) {

    using G = HoldGraph;
    g.n.clear(), g.id.clear(), g.liked.clear();
    const Color us    = rootHolder ? root.side_to_move() : ~root.side_to_move();
    auto        keyOf = [](const Position& p, bool holder) { return CageTable::sided(p.raw_key(), holder); };
    auto        money = [&](const Position& p) {
        int v = 0;
        for (PieceType t : {PAWN, KNIGHT, BISHOP, ROOK, QUEEN})
        {
            const int w = t == PAWN ? 1 : t == ROOK ? 5 : t == QUEEN ? 9 : 3;
            v += w * (popcount(p.pieces(us, t)) - popcount(p.pieces(~us, t)));
        }
        return v;
    };
    const int floor = money(root) - plan.loss;

    std::deque<int>  todo;
    std::vector<int> dead;
    const int        rootId = g.add(root, keyOf(root, rootHolder), rootHolder);
    todo.push_back(rootId);

    // Give a holder node its next move; false when none is left
    auto advance = [&](int i) {
        auto& x  = g.n[i];
        int   at = -1;
        for (int c = int(x.cand.size()) - 1; c >= 0; --c)  // closing the circle comes first
        {
            auto it = g.id.find(x.cand[c].key);
            if (it != g.id.end() && g.n[it->second].status != G::LOST && (g.n[it->second].expanded || g.n[it->second].status == G::SAFE))
            {
                at = c;
                break;
            }
        }
        while (!x.cand.empty())
        {
            if (at < 0)
            {
                int top = -(1 << 30);
                for (int c = 0; c < int(x.cand.size()); ++c)
                {
                    auto      l = g.liked.find(x.cand[c].setup);
                    const int v = x.cand[c].order
                                + (l == g.liked.end() ? 0 : std::clamp(l->second, -30, 30) * (plan.eval ? 5 : 3));
                    if (v >= top)
                        top = v, at = c;
                }
            }
            const int c = at;
            at          = -1;
            const auto cand = x.cand[c];
            x.cand.erase(x.cand.begin() + c);
            auto it = g.id.find(cand.key);
            if (it != g.id.end() && g.n[it->second].status == G::LOST)
                continue;
            int child;
            if (it != g.id.end())
                child = it->second;
            else
            {
                Position  p;
                StateInfo a, b;
                p.set(g.n[i].fen, root.is_chess960(), &a);
                p.do_move(cand.move, b, nullptr);
                child = g.add(p, cand.key, false);
            }
            auto& y = g.n[i];  // add() may have moved the nodes
            y.child = child, y.move = cand.move, y.setup = cand.setup;
            ++g.liked[cand.setup];
            g.n[child].parents.push_back(i);
            if (!g.n[child].expanded && g.n[child].status == G::OPEN)
                todo.push_back(child);
            return true;
        }
        return false;
    };
    auto lose = [&](int i) {
        dead.push_back(i);
        while (!dead.empty())
        {
            const int d = dead.back();
            dead.pop_back();
            if (g.n[d].status == G::LOST)
                continue;
            g.n[d].status      = G::LOST;
            const auto parents = std::move(g.n[d].parents);
            for (int q : parents)
            {
                if (g.n[q].status == G::LOST)
                    continue;
                if (!g.n[q].holder)
                    dead.push_back(q);
                else if (g.n[q].child == d)
                {
                    g.liked[g.n[q].setup] -= 4;
                    if (!advance(q))
                        dead.push_back(q);
                }
            }
        }
    };
    auto needed = [&](int i) {
        if (i == rootId)
            return true;
        for (int q : g.n[i].parents)
            if (g.n[q].status != G::LOST && (!g.n[q].holder || g.n[q].child == i))
                return true;
        return false;
    };

    auto run = [&]() {
        while (!todo.empty() && g.n[rootId].status != G::LOST)
        {
            if (threads.stop || nodes >= cageLimit || int(g.n.size()) >= plan.size)
                return false;
            const int i = todo.front();
            todo.pop_front();
            if (g.n[i].expanded || g.n[i].status != G::OPEN || !needed(i))
                continue;
            g.n[i].expanded = true;
            Position  pos;
            StateInfo st0, st;
            pos.set(g.n[i].fen, root.is_chess960(), &st0);
            const bool     holder = g.n[i].holder;
            MoveList<LEGAL> moves(pos);
            auto            leaf = [&](u8 why) { g.n[i].status = G::SAFE, g.n[i].leaf = why; };
            if (!moves.size())
            {
                if (!pos.checkers())
                    leaf(G::STALEMATE);
                else if (holder)
                    lose(i);
                else
                    leaf(G::MATE_BY_HOLDER);
                continue;
            }
            if (pos.count<ALL_PIECES>(~us) == 1
                || (pos.count<ALL_PIECES>(us) == 1 && pos.count<ALL_PIECES>(~us) == 2
                    && (pos.pieces(~us, KNIGHT) | pos.pieces(~us, BISHOP))))
            {
                leaf(G::BARE);
                continue;
            }
            if (!holder && money(pos) < floor)
            {
                lose(i);  // outside the plan, so we do not claim it
                continue;
            }
            const int unit = std::max(1, UCIEngine::to_cp(Value(1000), pos));
            if (plan.judge && holder && i != rootId)
            {
                const Value lim = Value(std::clamp(plan.goal * 1000 / unit, -8000, 8000));
                accumulatorStacks[accNo].reset();
                Value v = qsearch<NonPV>(pos, holdStack, lim - 1, lim);
                if (v >= lim)
                    v = std::min(v, search<NonPV>(pos, holdStack, lim - 1, lim, int(options["CageConfirm"]), false));
                if (v >= lim && !threads.stop)
                {
                    leaf(G::JUDGED);
                    continue;
                }
            }
            if (!holder)
            {
                bool ok = true;
                std::vector<int> kids;
                for (const auto& m : moves)
                {
                    pos.do_move(m, st, nullptr);
                    ++nodes;
                    const int c = g.add(pos, keyOf(pos, true), true);
                    pos.undo_move(m);
                    if (g.n[c].status == G::LOST)
                    {
                        ok = false;
                        break;
                    }
                    kids.push_back(c);
                }
                if (!ok)
                {
                    lose(i);
                    continue;
                }
                for (int c : kids)
                {
                    g.n[c].parents.push_back(i);
                    if (!g.n[c].expanded && g.n[c].status == G::OPEN)
                        todo.push_back(c);
                }
                continue;
            }
            std::vector<G::Cand> cand;
            for (const auto& m : moves)
            {
                const PieceType pt    = type_of(pos.moved_piece(m));
                const bool      check = pos.gives_check(m);
                // The plan: which moves may the holder use?
                if (i != rootId && !pos.checkers() && !(plan.take && pos.capture(m) && pos.see_ge(m, VALUE_ZERO))
                    && ((plan.kind == HoldPlan::CHECKS && !check) || (plan.kind == HoldPlan::KING && pt != KING)
                        || (plan.kind == HoldPlan::QUIET && pt == PAWN)))
                    continue;
                if (i == rootId && plan.first != Move::none() && m != plan.first)
                    continue;
                int order = 0;
                if (plan.eval)
                {
                    accumulatorStacks[accNo].reset();
                    do_move(pos, m, st, check, nullptr);
                    order = MoveList<LEGAL>(pos).size() ? -int(qsearch<NonPV>(pos, holdStack, -VALUE_INFINITE, VALUE_INFINITE))
                                                        : 30000;
                    undo_move(pos, m);
                    if (threads.stop)
                        return false;
                    cand.push_back({m, 0, order, 0});
                    pos.do_move(m, st, nullptr);
                }
                else
                {
                    order = 40 * check + 100 * pos.capture(m) + (pt == KING ? 5 : pt == PAWN ? -20 : 0)
                          - (pos.see_ge(m, VALUE_ZERO) ? 0 : 300);
                    cand.push_back({m, 0, order, 0});
                    pos.do_move(m, st, nullptr);
                    ++nodes;
                    if (!MoveList<LEGAL>(pos).size())
                        cand.back().order = 30000;
                }
                cand.back().key   = keyOf(pos, false);
                cand.back().setup = G::setup_of(pos, us);
                pos.undo_move(m);
            }
            std::stable_sort(cand.begin(), cand.end(), [](const auto& a, const auto& b) { return a.order < b.order; });
            // Keep the best few, and every move that leads back to a known position
            if (int(cand.size()) > plan.width && !(i == rootId && plan.wideRoot))
            {
                std::vector<G::Cand> keep;
                const usize          cut = cand.size() - plan.width;
                for (usize c = 0; c < cand.size(); ++c)
                    if (c >= cut || g.id.count(cand[c].key))
                        keep.push_back(cand[c]);
                cand = std::move(keep);
            }
            g.n[i].cand = std::move(cand);
            if (!advance(i))
                lose(i);
        }
        return g.n[rootId].status != G::LOST;
    };

    while (true)
    {
        if (!run())
            return 0;
        // Everything looks closed: walk through the set once more to be sure
        std::vector<char> seen(g.n.size(), 0);
        std::vector<int>  walk{rootId};
        seen[rootId] = 1;
        int size = 0;
        for (usize w = 0; w < walk.size(); ++w)
        {
            const int i = walk[w];
            ++size;
            if (g.n[i].status == G::SAFE)
                continue;
            if (!g.n[i].expanded)
            {
                todo.push_back(i);
                continue;
            }
            auto visit = [&](int c) {
                if (!seen[c])
                    seen[c] = 1, walk.push_back(c);
            };
            if (g.n[i].holder)
                visit(g.n[i].child);
            else
            {
                Position  pos;
                StateInfo st0, st;
                pos.set(g.n[i].fen, root.is_chess960(), &st0);
                for (const auto& m : MoveList<LEGAL>(pos))
                {
                    pos.do_move(m, st, nullptr);
                    visit(g.id.at(keyOf(pos, true)));
                    pos.undo_move(m);
                }
            }
        }
        if (todo.empty())
        {
            best       = g.n[rootId].holder ? g.n[rootId].move : Move::none();
            holdJudged = 0;
            for (int i : walk)
                holdJudged += g.n[i].leaf == G::JUDGED;
            if (plan.dump)
                for (int i : walk)
                    sync_cout << "info string holdnode " << g.n[i].fen << " | "
                              << (g.n[i].status == G::SAFE ? "leaf" + std::to_string(int(g.n[i].leaf))
                                  : g.n[i].holder         ? UCIEngine::move(g.n[i].move, root.is_chess960())
                                                          : std::string("all"))
                              << sync_endl;
            return size;
        }
    }
}

// Inside the cage search: can we simply hold this position? Small sets are tried
// at once, bigger ones only where the cage search keeps coming back.
bool Search::Worker::hold_probe(CageTable& t, const Position& pos, Key key, bool ours) {

    static constexpr int SIZE[] = {60, 1500, 20000, 120000};
    if (t.held.count(key))
        return true;
    auto& p = t.probes[key];
    ++p.visits;
    // Our turn: can we give check for ever? Their turn: can we sit still for ever?
    for (int k = ours ? 0 : 2; k < (ours ? 2 : 4); ++k)
    {
        const int level = p.level[k];
        if (level > 3 || p.visits <= level)
            continue;
        const u64 all = cageLimit == ~u64(0) ? u64(nodes) + 1000000 : cageLimit;
        if (t.probeNodes + (level ? u64(SIZE[level]) * 8 : 0) > all * co.hold / 100)
            continue;
        HoldPlan plan;
        plan.kind  = k == 0 ? HoldPlan::CHECKS : k == 1 ? HoldPlan::ANY : k == 2 ? HoldPlan::KING : HoldPlan::QUIET;
        plan.width = k == 2 ? 8 : k == 3 ? 3 : 2;
        plan.loss  = k < 2 ? 99 : 0;
        plan.take  = k == 1;
        plan.judge = true, plan.goal = int(options["HoldGoal"]);
        plan.size = SIZE[level], plan.wideRoot = true;
        Move         best   = Move::none();
        const u64    before = nodes;
        static HoldGraph g;
        accNo       = 1;
        const int n = hold_visit(g, pos, ours, plan, best);
        accNo       = 0;
        t.probeNodes += u64(nodes) - before;
        if (n && !threads.stop)
        {
            t.held[key] = best;
            return true;
        }
        p.level[k] = int(g.n.size()) >= plan.size ? level + 1 : 9;
    }
    return false;
}

// "go nodes N" with HoldMode on: try one plan after the other, small sets first
void Search::Worker::hold_search(Stack* ss) {

    HoldGraph g;
    holdStack = ss + 1;
    struct Try {
        HoldPlan::Kind kind;
        int            width, loss;
        bool           eval;
    };
    const Try tries[] = {{HoldPlan::CHECKS, 2, 99, false}, {HoldPlan::KING, 2, 0, false},  {HoldPlan::QUIET, 2, 0, false},
                         {HoldPlan::ANY, 2, 0, true},      {HoldPlan::CHECKS, 9, 99, false}, {HoldPlan::KING, 8, 0, false},
                         {HoldPlan::QUIET, 3, 0, true},    {HoldPlan::ANY, 3, 99, true},     {HoldPlan::ANY, 6, 3, true}};
    const int only = int(options["HoldTry"]);
    std::string text = "open";
    Move        best = Move::none();
    for (int size = 300; text == "open" && size <= 5000000 && !threads.stop && nodes < cageLimit; size *= 5)
    {
        bool grew = false;
        for (usize i = 0; i < std::size(tries) && !threads.stop && nodes < cageLimit; ++i)
        {
            if (only && only != 20 && only != int(i) + 1)
                continue;
            HoldPlan plan;
            plan.kind = tries[i].kind, plan.width = tries[i].width, plan.loss = tries[i].loss, plan.eval = tries[i].eval;
            if (only == 20)
            {
                if (i)
                    break;
                plan.kind = HoldPlan::Kind(int(options["XKind"])), plan.width = int(options["XWidth"]);
                plan.loss = int(options["XLoss"]), plan.eval = int(options["XEval"]), plan.take = int(options["XTake"]);
            }
            plan.first = limits.searchmoves.size() == 1 ? rootMoves[0].pv[0] : Move::none();
            plan.size = size, plan.dump = int(options["HoldDump"]), plan.wideRoot = true;
            plan.judge = int(options["HoldMode"]) == 2, plan.goal = int(options["HoldGoal"]);
            const int n = hold_visit(g, rootPos, true, plan, best);
            grew |= int(g.n.size()) >= size;
            if (n)
            {
                text = std::string(holdJudged ? "judged" : "proved") + " plan " + std::to_string(i + 1) + " size "
                     + std::to_string(n) + " leaves " + std::to_string(holdJudged);
                break;
            }
        }
        if (!grew)
            break;
    }
    if (best == Move::none())
        best = rootMoves[0].pv[0];
    sync_cout << "info string hold " << text << " nodes " << u64(nodes) << " move "
              << UCIEngine::move(best, rootPos.is_chess960()) << sync_endl;
    main_manager()->updates.onBestmove(UCIEngine::move(best, rootPos.is_chess960()), "");
}

void CageBoard::publish(Move m_, const std::string& line_, int goal_, int below_, bool sure_) {
    std::lock_guard<std::mutex> guard(m);
    move = m_, line = line_, goal = goal_, below = below_, sure = sure_;
    found = true;
}

void CageBoard::withdraw() {
    std::lock_guard<std::mutex> guard(m);
    found = false;
}

// Does the cage know something better than a score of v?
bool CageBoard::beats(Value v, const Position& pos) const {
    if (!found || v == -VALUE_INFINITE || is_win(v))
        return false;
    // A mate that Stockfish has found is a proof, a judged draw is not
    return is_loss(v) ? goal > 0 || sure : UCIEngine::to_cp(v, pos) < below;
}

// Prepare a stack and the values that a normal search expects to find
Search::Stack* Search::Worker::cage_prepare(Stack* stack) {

    Stack* ss                  = stack + 7;
    for (int i = 7; i > 0; --i)
    {
        (ss - i)->continuationHistory           = &continuationHistory[0][0][NO_PIECE][0];
        (ss - i)->continuationCorrectionHistory = &continuationCorrectionHistory[NO_PIECE][0];
        (ss - i)->staticEval                    = VALUE_NONE;
    }
    for (int i = 0; i <= MAX_PLY + 2; ++i)
    {
        (ss + i)->ply                           = i;
        (ss + i)->continuationHistory           = &continuationHistory[0][0][NO_PIECE][0];
        (ss + i)->continuationCorrectionHistory = &continuationCorrectionHistory[NO_PIECE][0];
    }

    read_cage_options();
    optimism[WHITE] = optimism[BLACK] = VALUE_ZERO;
    // What a normal search expects to find prepared
    rootDelta = 100, rootDepth = 60, nmpMinPly = 0, selDepth = 0, pvIdx = 0;
    lowPlyHistory.fill(97);
    for (int i = 0; i < 7; ++i)
        (ss - i)->currentMove = Move::none();

    return ss;
}

#include "save_search.h"

void Search::Worker::cage_search() {

    constexpr u32 INF = CageTable::INF;
    static CageTable table;
    table.clear();

    Stack  stack[MAX_PLY + 10] = {}, second[MAX_PLY + 10];
    Stack* ss                  = cage_prepare(stack);
    std::copy(std::begin(stack), std::end(stack), std::begin(second));
    holdStack = second + 8;
    cageGoal  = int(options["CageGoal"]);
    cageLimit = limits.nodes ? u64(limits.nodes) : ~u64(0);
    if (int(options["HoldMode"]))
    {
        hold_search(ss);
        return;
    }

    cage_visit(table, rootPos, ss, true, INF, INF);

    u32         phi, delta;
    std::string roots, line;
    const auto  pv = cage_line(table, phi, delta, &roots);
    for (Move m : pv)
        line += " " + UCIEngine::move(m, rootPos.is_chess960());
    sync_cout << "info string cage " << (phi == 0 ? "reached" : delta == 0 ? "refuted" : "open")
              << " cost " << phi << " against " << delta << " nodes " << u64(nodes) << " line" << line
              << " roots" << roots << sync_endl;
    main_manager()->updates.onBestmove(pv.empty() ? "0000" : UCIEngine::move(pv[0], false), "");
}

// The cage search as one thread of a normal search. It works on its questions in turns, shares
// the hash table with Stockfish in both directions, and joins the normal search when Stockfish
// sees a win by itself or when there is nothing left to ask.
void Search::Worker::cage_thread() {

    constexpr u32 INF = CageTable::INF;
    struct Question {
        int  goal, below, share;  // believe it when Stockfish's score is below `below`
        bool open = true;
    };
    const int   saveShare = int(options["Save"]);
    Question    ask[] = {{500, 200, int(options["CageShare"])}, {250, 100, 1}, {-30, -200, 1}};
    if (saveShare)
        ask[2].open = false;  // the save search asks this better
    auto&       board = threads.cageBoard;
    static std::unique_ptr<CageTable> tables[std::size(ask)];
    for (auto& t : tables)
    {
        if (!t)
            t = std::make_unique<CageTable>(), t->seenMax = 300000;
        t->clear();
    }
    Stack stack[MAX_PLY + 10] = {}, second[MAX_PLY + 10];
    Stack* ss      = nullptr;
    auto   prepare = [&] {
        std::memset(static_cast<void*>(stack), 0, sizeof stack);
        ss = cage_prepare(stack);
        std::copy(std::begin(stack), std::end(stack), std::begin(second));
        holdStack = second + 8;
    };
    auto text = [&](const std::vector<Move>& pv) {
        std::string line;
        for (Move m : pv)
            line += (line.empty() ? "" : " ") + UCIEngine::move(m, rootPos.is_chess960());
        return line;
    };

    // Save search: two trees that weigh "few own moves left" differently, because each finds
    // draws that the other one misses
    struct Saver {
        SaveTree t;
        int      scale, mad, share;
        bool     told = false;
    };
    static Saver savers[2];
    savers[0].scale = 32, savers[0].mad = 1, savers[0].share = saveShare;
    savers[1].scale = 16, savers[1].mad = 0, savers[1].share = (saveShare + 1) / 2;
    for (auto& s : savers)
        s.t.clear(rootPos.side_to_move()), s.told = false;
    int  speaker = -1;     // the tree whose claim is on the board
    bool won     = false;  // a forced win beats every draw
    if (saveShare)
    {
        // Still on the way of the last proof? Then go on with it
        auto it = board.plan.find(rootPos.raw_key());
        if (it != board.plan.end() && MoveList<LEGAL>(rootPos).contains(it->second))
            board.publish(it->second, UCIEngine::move(it->second, rootPos.is_chess960()), ask[2].goal, ask[2].below, false);
    }

    for (u64 slice = 100000; !threads.stop; slice = std::min<u64>(slice * 3 / 2, 3000000))
    {
        bool busy = false;
        for (usize q = 0; q < std::size(ask) && !threads.stop; ++q)
        {
            const int score = board.score;
            if (!ask[q].open || (score != 0x7fffffff && score >= 200))
                continue;
            busy = true;
            if (ask[q].goal <= 0 && (score == 0x7fffffff || score >= ask[q].below))
                continue;
            prepare();
            cageGoal  = ask[q].goal;
            if (cageGoal > 0)
                co.hold = 0;
            else
                co.hold = 50;
            cageLimit = u64(nodes) + slice * ask[q].share;
            tables[q]->path.clear();
            cage_visit(*tables[q], rootPos, ss, true, INF, INF);
            auto* r = tables[q]->probe(CageTable::sided(rootPos.raw_key(), true));
            if (!r || (r->phi && r->delta))
                continue;
            ask[q].open = false;
            if (r->phi == 0)
            {
                u32        phi, delta;
                const auto pv = cage_line(*tables[q], phi, delta, nullptr);
                if (pv.empty())
                    continue;
                const std::string line = text(pv);
                sync_cout << "info string cage found " << cageGoal << " below " << ask[q].below << " nodes "
                          << u64(nodes) << " line " << line << sync_endl;
                board.publish(pv[0], line, cageGoal, ask[q].below);
                won |= cageGoal > 0;
                for (usize k = q + 1; k < std::size(ask); ++k)
                    ask[k].open = false;  // a smaller promise is of no use now
            }
        }
        // Are we lost? Only then is it time to give everything away. Not when Stockfish has seen a
        // forced mate: that is a proof already
        for (int i = 0; i < 2 && saveShare && !won && !threads.stop; ++i)
        {
            auto&     s     = savers[i];
            const int score = board.score;
            if (score == 0x7fffffff || score >= ask[2].below || score <= -30000 || s.t.claim.final || s.t.n.size() >= 3000000
                || (!s.t.n.empty() && s.t.n[0].lost()))
                continue;
            if (speaker >= 0 && speaker != i)
                continue;  // spend the time on checking the claim that we have
            busy = true;
            prepare();
            read_save_options();
            so.scale = s.scale, so.mad = s.mad, so.goal = ask[2].goal;
            cageLimit = u64(nodes) + slice * s.share;
            save_run(s.t, ss);
            const auto& c    = s.t.claim;
            const bool  good = c.size && (!c.judged || c.depth >= so.publish);
            if (good)
            {
                if (speaker < 0)
                    sync_cout << "info string save found a draw, positions " << c.size << " judged " << c.judged << " nodes "
                              << u64(nodes) << " line " << text(c.line) << sync_endl;
                speaker    = i;
                board.plan = c.plan;
                board.publish(c.line[0], text(c.line), ask[2].goal, ask[2].below, !c.judged);
            }
            else if (speaker == i && !threads.stop)
            {
                sync_cout << "info string save takes the draw back, nodes " << u64(nodes) << sync_endl;
                speaker = -1;
                board.plan.clear(), board.withdraw();
            }
        }
        if (!busy)
            break;
    }
    if (threads.stop)
        return;
    rootDepth = 0, selDepth = 0, nmpMinPly = 0, cageHelper = false;
    iterative_deepening();
}

// The line behind the numbers in the table
std::vector<Move> Search::Worker::cage_line(CageTable& table, u32& phi, u32& delta, std::string* roots) {

    constexpr u32 INF = CageTable::INF;

    // Report the line: at our nodes the move closest to the goal, at theirs the hardest defence
    auto*             r = table.probe(CageTable::sided(rootPos.raw_key(), true));
    phi = r ? r->phi : 1, delta = r ? r->delta : 1;
    std::vector<Move> pv;
    std::deque<StateInfo> sts;
    bool                  ours = true;
    while (pv.size() < 60)
    {
        if (ours && table.held.count(CageTable::sided(rootPos.raw_key(), true)))
        {
            pv.push_back(table.held[CageTable::sided(rootPos.raw_key(), true)]);
            break;
        }
        Move m = Move::none();
        u32  bestScore = INF + 1;
        for (const auto& x : MoveList<LEGAL>(rootPos))
        {
            StateInfo st;
            rootPos.do_move(x, st, nullptr);
            const bool dead = !MoveList<LEGAL>(rootPos).size();
            auto*      h    = table.probe(CageTable::sided(rootPos.raw_key(), !ours));
            u32        v    = h ? h->delta : INF;
            const u32  p    = h ? h->phi : 1;
            if (dead)
                v = (rootPos.checkers() ? ours : cageGoal <= 0) == ours ? 0 : INF;
            rootPos.undo_move(x);
            if (pv.empty() && h && roots)
                *roots += " " + UCIEngine::move(x, rootPos.is_chess960()) + ":" + std::to_string(v) + "/"
                       + std::to_string(p);
            if (v < bestScore)
                bestScore = v, m = x;
        }
        if (m == Move::none())
            break;
        pv.push_back(m);
        sts.emplace_back();
        rootPos.do_move(m, sts.back(), nullptr);
        ours = !ours;
        if (rootPos.is_repetition(int(pv.size())))
            break;
    }
    for (usize i = pv.size(); i-- > 0;)
        rootPos.undo_move(pv[i]);
    return pv;
}

// Main iterative deepening loop. It calls search() repeatedly with increasing
// depth until the allocated thinking time has been consumed, the user stops
// the search, or the maximum search depth is reached.
// A rival never looks at the move that Stockfish likes best at the moment. All other moves get
// the full search that they would only get if the favourite failed. A second rival also leaves
// out the favourite of the first one, and so on.
void Search::Worker::skip_favourites() {
    std::vector<Move> out;
    for (int k = 0; k < rival; ++k)
    {
        const Move m = threads.cageBoard.favourite[k];
        if (m != Move::none() && std::find(out.begin(), out.end(), m) == out.end())
            out.push_back(m);
    }
    const auto unwanted = [&](const RootMove& r) { return std::find(out.begin(), out.end(), r.pv[0]) != out.end(); };
    if (rootMoves.size() + skipped.size() <= out.size())
        return;
    RootMoves back;
    for (auto& r : skipped)
        if (!unwanted(r))
            back.push_back(r);
    skipped.erase(std::remove_if(skipped.begin(), skipped.end(), [&](const RootMove& r) { return !unwanted(r); }), skipped.end());
    for (auto& r : rootMoves)
        if (unwanted(r))
            skipped.push_back(r);
    rootMoves.erase(std::remove_if(rootMoves.begin(), rootMoves.end(), unwanted), rootMoves.end());
    for (auto& r : back)
        rootMoves.push_back(r);
}

bool Search::Worker::iterative_deepening() {

    SearchManager* mainThread = (is_mainthread() ? main_manager() : nullptr);

    PVMoves pv;

    RootPVMoves lastBestMovePV;
    Depth       lastBestMoveDepth = 0;
    Value       lastBestMoveScore = -VALUE_INFINITE;

    Value  alpha, beta;
    Value  bestValue     = -VALUE_INFINITE;
    Color  us            = rootPos.side_to_move();
    double timeReduction = 1, totBestMoveChanges = 0;
    int    delta, iterIdx                        = 0;

    // Allocate stack with extra size to allow access from (ss - 7) to (ss + 2):
    // (ss - 7) is needed for update_continuation_histories(ss - 1) which accesses (ss - 6),
    // (ss + 2) is needed for initialization of cutOffCnt.
    Stack  stack[MAX_PLY + 10] = {};
    Stack* ss                  = stack + 7;

    for (int i = 7; i > 0; --i)
    {
        (ss - i)->continuationHistory =
          &continuationHistory[0][0][NO_PIECE][0];  // Use as a sentinel
        (ss - i)->continuationCorrectionHistory = &continuationCorrectionHistory[NO_PIECE][0];
        (ss - i)->staticEval                    = VALUE_NONE;
    }

    for (int i = 0; i <= MAX_PLY + 2; ++i)
        (ss + i)->ply = i;

    ss->pv = &pv;

    if (mainThread)
    {
        if (mainThread->bestPreviousScore == VALUE_INFINITE)
            mainThread->iterValue.fill(VALUE_ZERO);
        else
            mainThread->iterValue.fill(mainThread->bestPreviousScore);
    }

    usize multiPV = usize(options["MultiPV"]);
    Skill skill(options["Skill Level"], options["UCI_LimitStrength"] ? int(options["UCI_Elo"]) : 0);

    // When playing with strength handicap enable MultiPV search that we will
    // use behind-the-scenes to retrieve a set of possible moves.
    if (skill.enabled())
        multiPV = std::max(multiPV, usize(4));

    multiPV = std::min(multiPV, rootMoves.size());

    int  searchAgainCounter = 0;
    bool uciPvSent          = false;

    lowPlyHistory.fill(102);

    for (Color c : {WHITE, BLACK})
        for (int i = 0; i < UINT_16_HISTORY_SIZE; i++)
            mainHistory[c][i] = mainHistory[c][i] * 729 / 1024;

    // Iterative deepening loop until requested to stop or the target depth is reached
    while (rootDepth + 1 < MAX_PLY && !threads.stop
           && !(limits.depth && mainThread && rootDepth >= limits.depth))
    {
        rootDepth++;
        if (rival)
            skip_favourites();

        // Age out PV variability metric and signal the start of a new iteration
        if (mainThread)
        {
            totBestMoveChanges /= 2;
            uciPvSent = false;
        }

        // Save the last iteration's scores before the first PV line is searched and
        // all the move scores except the (new) PV are set to -VALUE_INFINITE.
        for (usize i = 0; i < rootMoves.size(); ++i)
        {
            rootMoves[i].previousScore      = rootMoves[i].score;
            rootMoves[i].previousPV         = rootMoves[i].pv;
            rootMoves[i].previousScoreExact = i < multiPV;
        }

        usize pvFirst = pvLast = 0;

        if (!threads.increaseDepth)
            searchAgainCounter++;

        // MultiPV loop: we perform a full root search for each PV line
        for (pvIdx = 0; pvIdx < multiPV; ++pvIdx)
        {
            if (pvIdx == pvLast)
            {
                pvFirst = pvLast;
                for (pvLast++; pvLast < rootMoves.size(); pvLast++)
                    if (rootMoves[pvLast].tbRank != rootMoves[pvFirst].tbRank)
                        break;
            }

            lastIterationIdxPV = rootMoves[pvIdx].previousPV;

            // Reset UCI info selDepth for each depth and each PV line
            selDepth = 0;

            // Reset aspiration window starting size
            delta     = 5 + threadIdx % 8 + std::abs(rootMoves[pvIdx].meanSquaredScore) / 10193;
            Value avg = rootMoves[pvIdx].averageScore;
            alpha     = std::max(avg - delta, -VALUE_INFINITE);
            beta      = std::min(avg + delta, VALUE_INFINITE);

            // Adjust optimism based on root move's averageScore
            optimism[us]  = 114 * avg / (std::abs(avg) + 85);
            optimism[~us] = -optimism[us];

            // Start with a small aspiration window and, in the case of a fail
            // high/low, enlarge the window progressively.
            int failedHighCnt = 0;
            while (true)
            {
                // Adjust the effective depth searched, but ensure at least one
                // effective increment for every four searchAgain steps (see issue #2717).
                Depth adjustedDepth =
                  std::max(1, rootDepth - failedHighCnt - 3 * (searchAgainCounter + 1) / 4);
                rootDelta = beta - alpha;
                bestValue = search<Root>(rootPos, ss, alpha, beta, adjustedDepth, false);

                // Bring the best move to the front. It is critical that sorting
                // is done with a stable algorithm because all the values but the
                // first and eventually the new best one is set to -VALUE_INFINITE
                // and we want to keep the same order for all the moves except the
                // new PV that goes to the front. Note that in the case of MultiPV
                // search the already searched PV lines are preserved.
                std::stable_sort(rootMoves.begin() + pvIdx, rootMoves.begin() + pvLast);

                // If search has been stopped, we break immediately. Sorting is
                // safe because RootMoves is still valid, although it refers to
                // the previous iteration.
                if (threads.stop)
                    break;

                // When failing high/low give some update before a re-search. To avoid
                // excessive output that could hang GUIs like Fritz 19, only start
                // at nodes > 10M (rather than depth N, which can be reached quickly).
                if (mainThread && multiPV == 1 && (bestValue <= alpha || bestValue >= beta)
                    && nodes > NODES_LIMIT_OUTPUT)
                    main_manager()->output_pv(*this, threads, tt, rootDepth);

                // In case of failing low/high increase aspiration window and re-search,
                // otherwise exit the loop.
                if (bestValue <= alpha)
                {
                    beta  = alpha;
                    alpha = std::max(bestValue - delta, -VALUE_INFINITE);

                    failedHighCnt = 0;
                    if (mainThread)
                        mainThread->stopOnPonderhit = false;
                }
                else if (bestValue >= beta)
                {
                    alpha = std::max(beta - delta, alpha);
                    beta  = std::min(bestValue + delta, VALUE_INFINITE);
                    ++failedHighCnt;
                }
                else
                    break;

                delta += 47 * delta / 128;

                assert(alpha >= -VALUE_INFINITE && beta <= VALUE_INFINITE);
            }

            if (threads.stop && pvIdx)
            {
                // In multiPV analysis we do not let aborted searches spoil
                // mated-in/TB loss scores from a completed search in an earlier
                // PV line. Hence we guard against an aborted pvIdx line overtaking
                // pvIdx - 1 when pvIdx - 1 is a proven loss. Moreover, we do not
                // trust an exact loss score from an aborted search.
                if ((is_loss(rootMoves[pvIdx - 1].score) && rootMoves[pvIdx] < rootMoves[pvIdx - 1])
                    || rootMoves[pvIdx].is_exact_loss())
                {
                    // If previousScore is exact and worse than pvIdx - 1, we
                    // can safely use it. If it is equal, we make sure it cannot
                    // overtake pvIdx - 1.
                    if (rootMoves[pvIdx].previousScore != -VALUE_INFINITE
                        && rootMoves[pvIdx].previousScoreExact
                        && rootMoves[pvIdx].previousScore <= rootMoves[pvIdx - 1].score)
                    {
                        rootMoves[pvIdx].score = rootMoves[pvIdx].uciScore =
                          rootMoves[pvIdx].previousScore;
                        rootMoves[pvIdx].previousScore = -VALUE_INFINITE;
                        rootMoves[pvIdx].pv            = rootMoves[pvIdx].previousPV;
                        rootMoves[pvIdx].unset_inexact();
                    }

                    // Otherwise, if we can, we cap the score to the best possible, and mark
                    // the score as inexact (also a valid excuse for the incomplete PV).
                    else
                    {
                        if (is_loss(rootMoves[pvIdx - 1].score))
                        {
                            rootMoves[pvIdx].score = rootMoves[pvIdx].uciScore =
                              rootMoves[pvIdx - 1].score;
                            rootMoves[pvIdx].previousScore = -VALUE_INFINITE;
                            rootMoves[pvIdx].pv.resize(1);
                            rootMoves[pvIdx].inexactUpper = true;
                        }
                        else
                            rootMoves[pvIdx].inexactUpper = false;

                        rootMoves[pvIdx].inexactLower = !rootMoves[pvIdx].inexactUpper;
                    }
                }

                // Finally, we mark all loss scores from partially searched moves as inexact.
                for (usize i = pvIdx + 1; i < multiPV; ++i)
                    if (rootMoves[i].is_exact_loss())
                        rootMoves[i].inexactLower = true;
            }

            // Sort the PV lines searched so far and update the GUI
            std::stable_sort(rootMoves.begin() + pvFirst, rootMoves.begin() + pvIdx + 1);

            if (mainThread && !threads.stop && (pvIdx + 1 == multiPV || nodes > NODES_LIMIT_OUTPUT))
            {
                main_manager()->output_pv(*this, threads, tt, rootDepth);
                uciPvSent = (pvIdx + 1 == multiPV);
            }

            if (threads.stop)
                break;
        }

        const bool forgottenMate = lastBestMoveScore != -VALUE_INFINITE
                                && is_mate_or_mated(lastBestMoveScore)
                                && (std::abs(rootMoves[0].score) < std::abs(lastBestMoveScore)
                                    || rootMoves[0].is_inexact());

        if (!threads.stop)
        {
            if (lastBestMovePV.empty() || lastBestMovePV[0] != rootMoves[0].pv[0])
                lastBestMoveDepth = rootDepth;

            // Do not replace (shorter) mate scores from a previous iteration
            if (!forgottenMate)
            {
                lastBestMovePV    = rootMoves[0].pv;
                lastBestMoveScore = rootMoves[0].score;
            }
        }

        const bool abortedLossSearch = threads.stop && !pvIdx && rootMoves[0].is_exact_loss();

        // An exact mated-in/TB-loss score from an aborted search cannot be
        // trusted: the loss could be delayed or refuted upon exploring the
        // remaining root-moves. Thus here we roll back to the score from the
        // previous iteration. We do the same if a search has failed to recover
        // a mate score that was found in a previous iteration.
        if (abortedLossSearch || (rootMoves[0].score != -VALUE_INFINITE && forgottenMate))
        {
            // Bring the last best move to the front for best thread selection
            if (!lastBestMovePV.empty())
            {
                Utility::move_to_front(rootMoves, [&lastPV = std::as_const(lastBestMovePV)](
                                                    const auto& rm) { return rm == lastPV[0]; });
                rootMoves[0].score = rootMoves[0].uciScore = lastBestMoveScore;
                rootMoves[0].pv                            = lastBestMovePV;
                rootMoves[0].unset_inexact();

                if (mainThread)
                    uciPvSent = false;
            }
            // For an aborted d1 search we label the loss score as inexact
            else if (abortedLossSearch)
                rootMoves[0].inexactLower = true;
        }

        // Have we found a "mate in x" after a completed iteration?
        if (limits.mate && !threads.stop && is_mate_or_mated(rootMoves[0].score)
            && VALUE_MATE - std::abs(rootMoves[0].score) <= 2 * limits.mate)
            threads.stop = true;

        if (rival && !threads.stop)
            threads.cageBoard.favourite[rival] = rootMoves[0].pv[0];

        if (!mainThread)
            continue;

        // If the skill level is enabled and time is up, pick a sub-optimal best move
        if (skill.enabled() && skill.time_to_pick(rootDepth))
            skill.pick_best(rootMoves, multiPV);

        // Use part of the gained time from a previous stable move for the current move
        for (auto&& th : threads)
        {
            totBestMoveChanges += th->worker->bestMoveChanges;
            th->worker->bestMoveChanges = 0;
        }

        // Do we have time for the next iteration? Can we stop searching now?
        if (limits.use_time_management() && !threads.stop && !mainThread->stopOnPonderhit)
        {
            u64 nodesEffort = rootMoves[0].effort * 100000 / std::max(u64(1), u64(nodes));

            double fallingEval = (11.48 + 2.30 * (mainThread->bestPreviousAverageScore - bestValue)
                                  + 1.1 * (mainThread->iterValue[iterIdx] - bestValue))
                               / 100.0;
            fallingEval = std::clamp(fallingEval, 0.576, 1.728);

            // If the bestMove is stable over several iterations, reduce time accordingly
            timeReduction = std::clamp(
              interpolate(double(rootDepth - lastBestMoveDepth), 4.96, 18.79, 0.639, 1.712), 0.629,
              1.544);

            double reduction =
              (1.468 + mainThread->previousTimeReduction) / (2.284 * timeReduction);

            double bestMoveInstability = 1.077 + 2.229 * totBestMoveChanges / threads.size();

            double highBestMoveEffort = std::clamp(
              interpolate(i64(nodesEffort), i64(75800), i64(104510), 0.969, 0.714), 0.693, 0.838);

            double totalTime = mainThread->tm.optimum() * fallingEval * reduction
                             * bestMoveInstability * highBestMoveEffort;

            if (rootMoves.size() == 1)
                // Cap used time to 0.5s for a better viewer experience
                totalTime = std::min(500.0, totalTime);

            auto elapsedTime = elapsed();

            // Stop the search if we have exceeded totalTime or maximum time,
            // or if we know that there are no better moves in the analysed line(s).
            if (elapsedTime > std::min(totalTime, double(mainThread->tm.maximum()))
                || rootMoves[multiPV - 1].score >= mate_in(3) || rootMoves[0].score == mated_in(2))
            {
                // If we are allowed to ponder do not stop the search now but
                // keep pondering until the GUI sends "ponderhit" or "stop".
                if (mainThread->ponder)
                    mainThread->stopOnPonderhit = true;
                else
                    threads.stop = true;
            }
            else
                threads.increaseDepth = mainThread->ponder || elapsedTime <= totalTime * 0.50;
        }

        mainThread->iterValue[iterIdx] = bestValue;
        iterIdx                        = (iterIdx + 1) & 3;
    }

    if (!mainThread)
        return false;

    mainThread->previousTimeReduction = timeReduction;

    // If the skill level is enabled, swap the best PV line with the sub-optimal one
    if (skill.enabled())
        std::swap(rootMoves[0],
                  *std::find(rootMoves.begin(), rootMoves.end(),
                             skill.best ? skill.best : skill.pick_best(rootMoves, multiPV)));

    return uciPvSent;
}


void Search::Worker::do_move(Position& pos, const Move move, StateInfo& st, Stack* const ss) {
    do_move(pos, move, st, pos.gives_check(move), ss);
}

void Search::Worker::do_move(
  Position& pos, const Move move, StateInfo& st, const bool givesCheck, Stack* const ss) {

    // prefetch_key() does not model castling, en passant or promotion exactly.
    // The correction-history prefetches also approximate castling and promotion.
    // For these rare moves the prefetches land on unused lines.
    prefetch(tt.first_entry(pos.prefetch_key(move)));

    bool capture = pos.capture_stage(move);

    if (ss != nullptr)
    {
        const Piece  pc = pos.moved_piece(move);
        const Square to = move.to_sq();

        prefetch(&(*(ss - 1)->continuationCorrectionHistory)[pc][to]);
        prefetch(&(*(ss - 3)->continuationCorrectionHistory)[pc][to]);
    }

    ++nodes;

    Dirties& dirties = accumulatorStacks[accNo].push();
    pos.do_move(move, st, givesCheck, dirties, &tt, &sharedHistory);

    if (ss != nullptr)
    {
        auto& dirtyPiece = dirties.dirtyPiece;
        ss->currentMove  = move;
        ss->continuationHistory =
          &continuationHistory[ss->inCheck][capture][dirtyPiece.pc][move.to_sq()];
        ss->continuationCorrectionHistory =
          &continuationCorrectionHistory[dirtyPiece.pc][move.to_sq()];
    }
}

void Search::Worker::do_null_move(Position& pos, StateInfo& st, Stack* const ss) {
    pos.do_null_move(st);
    ss->currentMove                   = Move::null();
    ss->continuationHistory           = &continuationHistory[0][0][NO_PIECE][0];
    ss->continuationCorrectionHistory = &continuationCorrectionHistory[NO_PIECE][0];
}

void Search::Worker::undo_move(Position& pos, const Move move) {
    pos.undo_move(move);
    accumulatorStacks[accNo].pop();
}

void Search::Worker::undo_null_move(Position& pos) { pos.undo_null_move(); }


// Reset histories, usually before a new game
void Search::Worker::clear() {
    mainHistory.fill(-5);
    captureHistory.fill(-742);

    // Each thread clears its part of the dynamically-sized shared histories.
    // The constant-size continuation history is initialized by thread 0 of each NUMA node.
    sharedHistory.correctionHistory.clear_range(-5, numaThreadIdx, numaTotal);
    sharedHistory.pawnHistory.clear_range(-1338, numaThreadIdx, numaTotal);

    if (numaThreadIdx == 0)
        for (bool inCheck : {false, true})
            for (StatsType c : {NoCaptures, Captures})
                for (auto& to : continuationHistory[inCheck][c])
                    for (auto& h : to)
                        h.fill(-586);

    ttMoveHistory = 0;

    for (auto& to : continuationCorrectionHistory)
        for (auto& h : to)
            h.fill(5);

    for (usize i = 1; i < reductions.size(); ++i)
        reductions[i] = int(2872 / 128.0 * std::log(i));

    refreshTable.clear(network[numaAccessToken]);
}


// Main search function for both PV and non-PV nodes
template<NodeType nodeType>
Value Search::Worker::search(
  Position& pos, Stack* ss, Value alpha, Value beta, Depth depth, const bool cutNode) {

    constexpr bool PvNode   = nodeType != NonPV;
    constexpr bool rootNode = nodeType == Root;
    const bool     allNode  = !(PvNode || cutNode);
    const bool     seekMate = rootDepth >= 16 && std::abs(rootMoves[pvIdx].score) >= 2000;

    // Dive into quiescence search when the depth reaches zero
    if (depth <= 0)
        return qsearch<PvNode ? PV : NonPV>(pos, ss, alpha, beta);

    // Limit the depth if extensions made it too large
    depth = std::min(depth, MAX_PLY - 1);

    // Check if we have an upcoming move that draws by repetition
    if (!rootNode && alpha < VALUE_DRAW && pos.upcoming_repetition(ss->ply))
    {
        alpha = value_draw(nodes);
        if (alpha >= beta)
            return alpha;
    }

    assert(-VALUE_INFINITE <= alpha && alpha < beta && beta <= VALUE_INFINITE);
    assert(PvNode || (alpha == beta - 1));
    assert(0 < depth && depth < MAX_PLY);
    assert(!(PvNode && cutNode));

    PVMoves   pv;
    StateInfo st;

    Key   posKey;
    Move  move, excludedMove, bestMove;
    Depth extension, newDepth;
    Value bestValue, value, eval, maxValue, probCutBeta;
    bool  givesCheck, improving, priorCapture, opponentWorsening;
    bool  capture, ttCapture;
    int   priorReduction;
    Piece movedPiece;

    SearchedList capturesSearched;
    SearchedList quietsSearched;

    // Step 1. Initialize node
    ss->inCheck   = pos.checkers();
    priorCapture  = pos.captured_piece();
    Color us      = pos.side_to_move();
    ss->moveCount = 0;
    bestValue     = -VALUE_INFINITE;
    maxValue      = VALUE_INFINITE;

    ss->followPV = rootNode
                || ((ss - 1)->followPV
                    && (static_cast<usize>(ss->ply - 1) < lastIterationIdxPV.size()
                        && (ss - 1)->currentMove == lastIterationIdxPV[ss->ply - 1]));

    // Check for the available remaining time
    if (is_mainthread())
        main_manager()->check_time(*this);

    // Used to send selDepth info to GUI (selDepth counts from 1, ply from 0)
    if (PvNode && selDepth < ss->ply + 1)
        selDepth = ss->ply + 1;

    if (!rootNode)
    {
        // Step 2. Check for aborted search or immediate draw
        if (threads.stop.load(std::memory_order_relaxed) || pos.is_draw(ss->ply)
            || ss->ply >= MAX_PLY)
            return (ss->ply >= MAX_PLY && !ss->inCheck) ? evaluate(pos) : value_draw(nodes);

        // Step 3. Mate distance pruning. Even if we mate at the next move our score
        // would be at best mate_in(ss->ply + 1), but if alpha is already bigger because
        // a shorter mate was found upward in the tree then there is no need to search
        // because we will never beat the current alpha. Equal and opposite logic applies
        // when being mated. In either case, return a fail-high score.
        alpha = std::max(mated_in(ss->ply), alpha);
        beta  = std::min(mate_in(ss->ply + 1), beta);
        if (alpha >= beta)
            return alpha;
    }

    assert(0 <= ss->ply && ss->ply < MAX_PLY);

    Square prevSq  = ((ss - 1)->currentMove).is_ok() ? ((ss - 1)->currentMove).to_sq() : SQ_NONE;
    bestMove       = Move::none();
    priorReduction = (ss - 1)->reduction;
    (ss - 1)->reduction = 0;
    ss->statScore       = 0;
    (ss + 2)->cutoffCnt = 0;

    const auto correctionValue = correction_value(*this, pos, ss);

    // Step 4. Transposition table lookup
    excludedMove                   = ss->excludedMove;
    posKey                         = pos.key();
    auto [ttHit, ttData, ttWriter] = tt.probe(posKey);

    ss->ttHit    = ttHit;
    ttData.move  = rootNode ? rootMoves[pvIdx].pv[0] : ttHit ? ttData.move : Move::none();
    ttData.value = ttHit ? value_from_tt(ttData.value, ss->ply, pos.rule50_count()) : VALUE_NONE;
    ss->ttPv     = excludedMove ? ss->ttPv : PvNode || (ttHit && ttData.is_pv);
    ttCapture    = ttData.move && pos.capture_stage(ttData.move);

    // Step 5. Static evaluation of the position
    Value unadjustedStaticEval = VALUE_NONE;

    // Skip early pruning when in check
    if (ss->inCheck)
        ss->staticEval = eval = (ss - 2)->staticEval;
    else if (excludedMove)
        unadjustedStaticEval = eval = ss->staticEval;
    else if (ss->ttHit)
    {
        // Never assume anything about values stored in TT
        unadjustedStaticEval = ttData.eval;
        if (!is_valid(unadjustedStaticEval))
            unadjustedStaticEval = evaluate(pos);

        ss->staticEval = eval = to_corrected_static_eval(unadjustedStaticEval, correctionValue);

        // ttValue can be used as a better position evaluation
        if (is_valid(ttData.value)
            && (ttData.bound & (ttData.value > eval ? BOUND_LOWER : BOUND_UPPER)))
            eval = ttData.value;
    }
    else
    {
        unadjustedStaticEval = evaluate(pos);
        ss->staticEval = eval = to_corrected_static_eval(unadjustedStaticEval, correctionValue);

        // Static evaluation is saved as it was before adjustment by correction history
        ttWriter.write(posKey, VALUE_NONE, ss->ttPv, BOUND_NONE, DEPTH_UNSEARCHED, Move::none(),
                       unadjustedStaticEval, tt.generation());
    }

    // Set up the improving flag, which is true if current static evaluation is
    // bigger than the previous static evaluation at our turn (if we were in
    // check at our previous move we go back until we weren't in check) and is
    // false otherwise. The improving flag is used in various pruning heuristics.
    // Similarly, opponentWorsening is true if our static evaluation is better
    // for us than at the last ply.
    improving         = ss->staticEval > (ss - 2)->staticEval;
    opponentWorsening = ss->staticEval > -(ss - 1)->staticEval;

    // Hindsight adjustment of reductions based on static evaluation difference
    if (priorReduction >= 3 && !opponentWorsening)
        depth++;
    if (priorReduction >= 2 && depth >= 2 && ss->staticEval + (ss - 1)->staticEval > 166)
        depth--;

    // Step 6. At non-PV nodes we check for an early TT cutoff. Note that we
    //         always check the validity of the TT value because of access races.
    if (!PvNode && !excludedMove && ttData.depth > depth - (ttData.value <= beta)
        && is_valid(ttData.value)
        && (ttData.bound & (ttData.value >= beta ? BOUND_LOWER : BOUND_UPPER))
        && (cutNode == (ttData.value >= beta) || depth > 4))
    {
        // If the ttMove is quiet, update move sorting heuristics on TT hit
        if (ttData.move && ttData.value >= beta)
        {
            // Bonus for a quiet ttMove that fails high
            if (!ttCapture)
                update_quiet_histories(pos, ss, *this, ttData.move, std::min(112 * depth, 695));

            // Extra penalty for early quiet moves of the previous ply
            if (prevSq != SQ_NONE && (ss - 1)->moveCount < 5 && !priorCapture)
                update_continuation_histories(ss - 1, pos.piece_on(prevSq), prevSq, -2210);
        }

        // Partial workaround for the graph history interaction problem.
        // For high rule50 counts don't produce transposition table cutoffs.
        if (pos.rule50_count() < 96)
        {
            if (depth >= 7 && ttData.move && pos.pseudo_legal(ttData.move) && pos.legal(ttData.move)
                && !is_decisive(ttData.value))
            {
                pos.do_move(ttData.move, st);
                Key nextPosKey                             = pos.key();
                auto [ttHitNext, ttDataNext, ttWriterNext] = tt.probe(nextPosKey);
                pos.undo_move(ttData.move);

                // Check that the ttValue after the tt move would also trigger a cutoff
                if (!is_valid(ttDataNext.value))
                    return ttData.value;

                if ((ttData.value >= beta) == (-ttDataNext.value >= beta))
                    return ttData.value;
            }
            else
                return ttData.value;
        }
    }  // No cutoff, but why? Compare the aspiration window to the inexact bound
    else if (!PvNode && !excludedMove && ttData.depth > depth - (ttData.value <= beta)
             && is_valid(ttData.value) && ttData.bound != BOUND_EXACT
             && ttData.bound & (ttData.value >= beta ? BOUND_UPPER : BOUND_LOWER) && depth > 5)
    {
        // If such a mismatch is the only reason cutoff failed, the TT entry is now useless
        ttWriter.penalize(1);
    }

    // Step 7. Tablebases probe
    if (!rootNode && !excludedMove && tbConfig.cardinality)
    {
        int piecesCount = pos.count<ALL_PIECES>();

        if (piecesCount <= tbConfig.cardinality
            && (piecesCount < tbConfig.cardinality || depth >= tbConfig.probeDepth)
            && pos.rule50_count() == 0 && !pos.can_castle(ANY_CASTLING))
        {
            TB::ProbeState err;
            TB::WDLScore   wdl = TB::probe_wdl(pos, &err);

            // Force check of time on the next occasion
            if (is_mainthread())
                main_manager()->callsCnt = 0;

            if (err != TB::ProbeState::FAIL)
            {
                ++tbHits;

                int drawScore = tbConfig.useRule50 ? 1 : 0;

                Value tbValue = VALUE_TB - ss->ply;

                // Use the range VALUE_TB to VALUE_TB_WIN_IN_MAX_PLY to score
                value = wdl < -drawScore ? -tbValue
                      : wdl > drawScore  ? tbValue
                                         : VALUE_DRAW + 2 * wdl * drawScore;

                Bound b = wdl < -drawScore ? BOUND_UPPER
                        : wdl > drawScore  ? BOUND_LOWER
                                           : BOUND_EXACT;

                if (b == BOUND_EXACT || (b == BOUND_LOWER ? value >= beta : value <= alpha))
                {
                    ttWriter.write(posKey, value_to_tt(value, ss->ply), ss->ttPv, b,
                                   std::min(MAX_PLY - 1, depth + 6), Move::none(), VALUE_NONE,
                                   tt.generation());

                    return value;
                }

                if (PvNode)
                {
                    if (b == BOUND_LOWER)
                        bestValue = value, alpha = std::max(alpha, bestValue);
                    else
                        maxValue = value;
                }
            }
        }
    }

    if (ss->inCheck)
        goto moves_loop;

    // Use static evaluation difference to improve quiet move ordering
    if (((ss - 1)->currentMove).is_ok() && !(ss - 1)->inCheck && !priorCapture)
    {
        int evalDiff = std::clamp(-int((ss - 1)->staticEval + ss->staticEval), -189, 194) + 60;
        mainHistory[~us][((ss - 1)->currentMove).raw()] << evalDiff * 11;
        if (!ttHit && type_of(pos.piece_on(prevSq)) != PAWN
            && ((ss - 1)->currentMove).type_of() != PROMOTION)
            sharedHistory.pawn_entry(pos)[pos.piece_on(prevSq)][prevSq] << evalDiff * 13;
    }


    // Step 8. Razoring
    // If eval is really low, skip search entirely and return the qsearch value
    if (!PvNode && eval < alpha - 482 * depth * depth)
        return qsearch<NonPV>(pos, ss, alpha, beta);

    // Step 9. Futility pruning: child node
    // The depth condition is important for mate finding. It should NOT be tuned.
    if (!ss->ttPv && depth < (seekMate ? 6 : 19) && eval >= beta && (!ttData.move || ttCapture)
        && !is_loss(beta) && !is_win(eval))
    {
        Value futilityMult = std::min(45 + depth * 4, 85);
        futilityMult -= 20 * !ss->ttHit;

        Value futilityMargin = futilityMult * depth
                             - (2789 * improving + 335 * opponentWorsening) * futilityMult / 1024
                             + std::abs(correctionValue) / 198435;

        if (eval - futilityMargin >= beta)
            return (661 * beta + 363 * eval) / 1024;
    }

    // Step 10. Null move search with verification search
    if (cutNode && ss->staticEval >= beta - 13 * depth - 47 * improving + 365 && !excludedMove
        && pos.non_pawn_material(us) && ss->ply >= nmpMinPly && beta >= -2000)
    {
        assert((ss - 1)->currentMove != Move::null());

        // Null move dynamic reduction based on depth
        Depth R = 7 + depth / 3 + std::max((ss->staticEval - beta) / 256, 0);
        do_null_move(pos, st, ss);

        Value nullValue = -search<NonPV>(pos, ss + 1, -beta, -beta + 1, depth - R, false);

        undo_null_move(pos);

        // Do not return unproven mate or TB scores
        if (nullValue >= beta && !is_win(nullValue))
        {
            if (nmpMinPly || depth < 16)
                return nullValue;

            // Recursive verification is not allowed
            assert(!nmpMinPly);

            // Do verification search at high depths, with null move pruning
            // disabled until ply exceeds nmpMinPly.
            nmpMinPly = ss->ply + 3 * (depth - R) / 4;

            Value v = search<NonPV>(pos, ss, beta - 1, beta, depth - R, false);

            nmpMinPly = 0;

            if (v >= beta)
                return nullValue;
        }
    }

    improving |= ss->staticEval >= beta;

    // Step 11. Internal iterative reductions
    // At sufficient depth, reduce depth for PV/Cut nodes without a TTMove.
    // (*Scaler) Making IIR more aggressive scales poorly.
    if (!ss->followPV && !allNode && depth >= 6 && !ttData.move)
        depth--;

    // Step 12. ProbCut
    // If we have a good enough capture (or queen promotion) and a reduced search
    // returns a value much above beta, we can (almost) safely prune the previous move.
    probCutBeta = beta + 241 - 64 * improving;
    if (depth >= 3 && !is_decisive(beta) && !(is_valid(ttData.value) && ttData.value < probCutBeta))
    {
        assert(probCutBeta < VALUE_INFINITE && probCutBeta > beta);

        MovePicker mp(pos, ttData.move, probCutBeta - ss->staticEval, &captureHistory);
        Depth      probCutDepth = depth - (improving ? 5 : 3);

        while ((move = mp.next_move()) != Move::none())
        {
            assert(move.is_ok());

            if (move == excludedMove || !pos.legal(move))
                continue;

            assert(pos.capture_stage(move));

            do_move(pos, move, st, ss);

            // Perform a preliminary qsearch to verify that the move holds
            value = -qsearch<NonPV>(pos, ss + 1, -probCutBeta, -probCutBeta + 1);

            // If the qsearch held, perform the regular search
            if (value >= probCutBeta && probCutDepth > 0)
                value = -search<NonPV>(pos, ss + 1, -probCutBeta, -probCutBeta + 1, probCutDepth,
                                       !cutNode);

            undo_move(pos, move);

            if (value >= probCutBeta)
            {
                // Save ProbCut data into transposition table
                ttWriter.write(posKey, value_to_tt(value, ss->ply), ss->ttPv, BOUND_LOWER,
                               probCutDepth + 1, move, unadjustedStaticEval, tt.generation());

                if (!is_decisive(value))
                    return value - (probCutBeta - beta);
            }
        }
    }

moves_loop:  // When in check, search starts here

    // Step 13. A small ProbCut idea
    probCutBeta = beta + 428;
    if ((ttData.bound & BOUND_LOWER) && ttData.depth >= depth - 4 && ttData.value >= probCutBeta
        && !is_decisive(beta) && is_valid(ttData.value) && !is_decisive(ttData.value))
        return probCutBeta;

    const PieceToHistory* contHist[] = {
      (ss - 1)->continuationHistory, (ss - 2)->continuationHistory, (ss - 3)->continuationHistory,
      (ss - 4)->continuationHistory, (ss - 5)->continuationHistory, (ss - 6)->continuationHistory};


    MovePicker mp(pos, ttData.move, depth, &mainHistory, &lowPlyHistory, &captureHistory, contHist,
                  &sharedHistory, ss->ply);

    value = bestValue;

    int moveCount = 0;

    // Step 14. Loop through all pseudo-legal moves until no moves remain
    // or a beta cutoff occurs.
    while ((move = mp.next_move()) != Move::none())
    {
        assert(move.is_ok());

        if (move == excludedMove)
            continue;

        // Check for legality
        if (!pos.legal(move))
            continue;

        // At root obey the "searchmoves" option and skip moves not listed in Root
        // Move List. In MultiPV mode we also skip PV moves that have been already
        // searched and those of lower "TB rank" if we are in a TB root position.
        if (rootNode && !std::count(rootMoves.begin() + pvIdx, rootMoves.begin() + pvLast, move))
            continue;

        ss->moveCount = ++moveCount;

        if (rootNode && is_mainthread() && nodes > NODES_LIMIT_OUTPUT)
        {
            main_manager()->updates.onIter(
              {depth, UCIEngine::move(move, pos.is_chess960()), moveCount + pvIdx});
        }
        if (PvNode)
            (ss + 1)->pv = nullptr;

        extension  = 0;
        capture    = pos.capture_stage(move);
        movedPiece = pos.moved_piece(move);
        givesCheck = pos.gives_check(move);

        // Calculate new depth for this move
        newDepth = depth - 1;

        int delta = beta - alpha;

        int r = reduction(improving, depth, moveCount, delta);

        // Increase reduction for ttPv nodes
        // (*Scaler) Larger values scale well.
        if (ss->ttPv)
            r += 929;

        // The rival looks harder at quiet ideas of its own side near the root
        if (rival && rivalWide && ss->ply < rivalWidePly && us == rootPos.side_to_move())
            r -= rivalWide;

        // Step 15. Pruning at shallow depths.
        // Depth conditions are important for mate finding.
        if (!rootNode && pos.non_pawn_material(us) && !is_loss(bestValue))
        {
            // Skip quiet moves if movecount exceeds our threshold
            if (moveCount >= (3 + depth * depth) / (2 - improving))
                mp.skip_quiet_moves();

            // Reduced depth of the next LMR search
            int lmrDepth = newDepth - r / 1024;

            if (capture || givesCheck)
            {
                Piece capturedPiece = pos.piece_on(move.to_sq());
                int   captHist = captureHistory[movedPiece][move.to_sq()][type_of(capturedPiece)];

                // Futility pruning for captures
                if (!givesCheck && lmrDepth < 8)
                {
                    Value futilityValue = ss->staticEval + 234 + 247 * lmrDepth
                                        + PieceValue[capturedPiece] + 134 * captHist / 1024;

                    if (futilityValue <= alpha)
                        continue;
                }

                // SEE based pruning for captures and checks.
                // Avoid pruning sacrifices of our last piece for stalemate.
                int margin = 177 * depth + captHist * 34 / 1024;
                if ((alpha >= VALUE_DRAW || pos.non_pawn_material(us) != PieceValue[movedPiece])
                    && !pos.see_ge(move, -margin))
                    continue;
            }
            else if (!ss->followPV || !PvNode)
            {
                int dIndex  = std::min(int(depth), int(lmrDivisor.size())) - 1;
                int history = (*contHist[0])[movedPiece][move.to_sq()]
                            + (*contHist[1])[movedPiece][move.to_sq()]
                            + sharedHistory.pawn_entry(pos)[movedPiece][move.to_sq()];

                // Continuation history based pruning
                if (history < -4136 * depth)
                    continue;

                history += 69 * mainHistory[us][move.raw()] / 32;

                // (*Scaler): Generally, lower divisors scale well
                lmrDepth += history / lmrDivisor[dIndex];

                Value futilityValue =
                  ss->staticEval + 119 * lmrDepth + 90 * (ss->staticEval > alpha) + 164;

                // Futility pruning: parent node
                // (*Scaler): Generally, more frequent futility pruning scales well
                if (!ss->inCheck && lmrDepth < 12 && futilityValue <= alpha)
                {
                    if (bestValue <= futilityValue && !is_decisive(bestValue)
                        && !is_win(futilityValue))
                        bestValue = futilityValue;
                    continue;
                }

                lmrDepth = std::max(lmrDepth, 0);

                // Prune moves with negative SEE
                if (!pos.see_ge(move, -23 * lmrDepth * lmrDepth))
                    continue;
            }
        }

        // Step 16. Singular Extensions
        //
        // We check for "only moves": if one move fails high on (alpha, beta) but all
        // others fail low on (alpha-s, beta-s), then that move is singular. Singular
        // moves are extended to better estimate the result of the (putatively)
        // forced line. If it's non-singular, we may do some pruning or reduction.
        //
        // Recursive excluded search is avoided. The `excludedMove` mechanism
        // was historically a hack and remains a bit fragile.
        //
        // (*Scaler) Generally, higher singularBeta (i.e closer to ttValue)
        // and lower extension margins scale well.
        if (!rootNode && move == ttData.move && !excludedMove && depth >= 6 + ss->ttPv
            && is_valid(ttData.value) && !is_decisive(ttData.value) && (ttData.bound & BOUND_LOWER)
            && ttData.depth >= depth - 3 && !is_shuffling(move, ss, pos) && !seekMate)
        {
            Value singularBeta  = ttData.value - (59 + 66 * (ss->ttPv && !PvNode)) * depth / 63;
            Depth singularDepth = newDepth / 2;

            ss->excludedMove = move;
            value = search<NonPV>(pos, ss, singularBeta - 1, singularBeta, singularDepth, cutNode);
            ss->excludedMove = Move::none();

            if (value < singularBeta)
            {
                int corrValAdj   = std::abs(correctionValue) / 198368;
                int doubleMargin = -2 + 204 * PvNode - 152 * !ttCapture - corrValAdj
                                 - 1175 * ttMoveHistory / 114178 - (ss->ply > rootDepth) * 38;
                int tripleMargin = 70 + 279 * PvNode - 188 * !ttCapture + 81 * ss->ttPv - corrValAdj
                                 - (ss->ply > rootDepth) * 43;

                extension =
                  1 + (value < singularBeta - doubleMargin) + (value < singularBeta - tripleMargin);

                depth++;
            }

            // Multi-cut pruning
            // Our ttMove is assumed to fail high based on the bound of the TT entry,
            // and if after excluding the ttMove with a reduced search we fail high
            // over the original beta, we assume this expected cut-node is not
            // singular (multiple moves fail high), and we can prune the whole
            // subtree by returning a softbound.
            else if (value >= beta && !is_decisive(value))
            {
                ttMoveHistory << -421 - 110 * depth;

                if (!ss->inCheck && value > ss->staticEval)
                {
                    const int bonus =
                      std::clamp(int(value - ss->staticEval) * singularDepth * 177 / 1024,
                                 -CORRECTION_HISTORY_LIMIT / 4, CORRECTION_HISTORY_LIMIT / 4);
                    update_correction_history(pos, ss, *this, bonus);
                }

                return value;
            }

            // Negative extensions
            // If other moves failed high over (ttValue - margin) without the
            // ttMove on a reduced search, but we cannot do multi-cut because
            // (ttValue - margin) is lower than the original beta, we do not know
            // if the ttMove is singular or can do a multi-cut, so we reduce the
            // ttMove in favor of other moves based on some conditions:

            // If the ttMove is assumed to fail high over current beta or
            // if we are on a cutNode
            else if (ttData.value >= beta || cutNode)
                extension = -3;
        }

        u64 nodeCount = rootNode ? u64(nodes) : 0;

        // Step 17. Make the move
        do_move(pos, move, st, givesCheck, ss);

        // Add extension to new depth
        newDepth += extension;

        // Step 18. Compute and apply late moves reductions/extensions (LMR)

        // Decrease reduction for PvNodes (*Scaler)
        if (ss->ttPv)
            r -= 3023 + PvNode * 1004 + (ttData.value > alpha) * 885
               + (ttData.depth >= depth) * (816 + cutNode * 940);

        // Base reduction offset to compensate for other tweaks
        r += 697;

        r -= moveCount * 65;
        r -= std::abs(correctionValue) / 26310;

        // Increase reduction for cut nodes
        if (cutNode)
            r += 4026 + 933 * !ttData.move;

        // Increase reduction if ttMove is a capture
        if (ttCapture)
            r += 1079;

        // Increase reduction if next ply has a lot of fail high
        if ((ss + 1)->cutoffCnt > 1)
            r += 264 + 1095 * ((ss + 1)->cutoffCnt > 2) + 1138 * allNode;

        // For first picked move (ttMove) reduce reduction
        else if (move == ttData.move)
            r -= 2179;

        if (capture)
            ss->statScore = 873 * int(PieceValue[pos.captured_piece()]) / 128
                          + captureHistory[movedPiece][move.to_sq()][type_of(pos.captured_piece())];
        else
            ss->statScore =
              (2252 * mainHistory[us][move.raw()] + 1126 * (*contHist[0])[movedPiece][move.to_sq()]
               + 1093 * (*contHist[1])[movedPiece][move.to_sq()])
              / 1024;

        // Decrease/increase reduction for moves with a good/bad history
        r -= ss->statScore * 439 / 4096;

        if (!capture && !is_decisive(alpha))
            r += 3 * std::clamp(alpha - eval, -64, 96);

        // Scale up reductions for expected ALL nodes
        if (allNode)
            r += r * 276 / (256 * depth + 268);

        // Apply the computed LMR
        if (depth >= 2 && moveCount > 1)
        {
            // In general we want to cap the LMR depth search at newDepth, but when
            // reduction is negative, we allow this move a limited search extension
            // beyond the first move depth.
            // To prevent problems when the max value is less than the min value,
            // std::clamp has been replaced by a more robust implementation.
            Depth d = std::max(1, std::min(newDepth - r / 1024, newDepth + 2)) + PvNode;

            ss->reduction = newDepth - d;
            value         = -search<NonPV>(pos, ss + 1, -(alpha + 1), -alpha, d, true);
            ss->reduction = 0;

            // Do a full-depth search when reduced LMR search fails high
            // (*Scaler) Shallower searches here don't scale well
            if (value > alpha)
            {
                // Adjust full-depth search based on LMR results - if the result was
                // good enough search deeper, if it was bad enough search shallower.
                const bool doDeeperSearch    = d < newDepth && value > bestValue + 53;
                const bool doShallowerSearch = value < bestValue + 8;

                newDepth += doDeeperSearch - doShallowerSearch;

                if (newDepth > d)
                    value = -search<NonPV>(pos, ss + 1, -(alpha + 1), -alpha, newDepth, !cutNode);

                // Post LMR continuation history updates
                update_continuation_histories(ss, movedPiece, move.to_sq(), 1334);
            }
        }

        // Step 19. Full-depth search when LMR is skipped
        else if (!PvNode || moveCount > 1)
        {
            // Increase reduction if ttMove is not present
            if (!ttData.move)
                r += 1127;

            // If expected reduction is high, we reduce search depth here
            value = -search<NonPV>(pos, ss + 1, -(alpha + 1), -alpha,
                                   newDepth - (r > 5234) - (r > 5487 && newDepth > 2), !cutNode);
        }

        // Step 20. For PV nodes only, do a full PV search on the first move
        // or after a fail high, otherwise let the parent node fail low with
        // value <= alpha and try another move.
        if (PvNode && (moveCount == 1 || value > alpha))
        {
            (ss + 1)->pv = &pv;
            (ss + 1)->pv->clear();

            // Extend move from transposition table if we are about to dive
            // into qsearch. Decisive score handling improves mate finding
            // and retrograde analysis.
            if (move == ttData.move
                && ((is_valid(ttData.value) && is_decisive(ttData.value) && ttData.depth > 0)
                    || ttData.depth > 1))
                newDepth = std::max(newDepth, 1);

            value = -search<PV>(pos, ss + 1, -beta, -alpha, newDepth, false);
        }

        // Step 21. Undo move
        undo_move(pos, move);

        assert(value > -VALUE_INFINITE && value < VALUE_INFINITE);

        // Step 22. Check for a new best move
        // If a stop occurred, the value of the search cannot be trusted,
        // and we return immediately without updating the best move,
        // principal variation or transposition table.
        if (threads.stop.load(std::memory_order_relaxed))
            return VALUE_ZERO;

        if (rootNode)
        {
            RootMove& rm = *std::find(rootMoves.begin(), rootMoves.end(), move);

            rm.effort += nodes - nodeCount;

            u64 N      = nodes - nodeCount;
            u64 E_prev = std::max(u64(1), rm.effort - N);

            // Exponential moving average parameters for root move
            constexpr u64 Scale          = 32;
            constexpr u64 ChiNumerator   = 3;
            constexpr u64 ChiDenominator = 2;   // Chi = 3/2 = 1.5
            constexpr u64 MinWeight      = 12;  // 37.5% minimum weight
            constexpr u64 MaxWeight      = 24;  // 75% maximum weight

            u64 w     = std::clamp((Scale * N * ChiDenominator)
                                     / (N * ChiDenominator + ChiNumerator * E_prev),
                                   MinWeight, MaxWeight);
            u64 w_mss = std::min(w, u64(16));
            i64 v2    = i64(value) * std::abs(value);

            if (rm.averageScore == -VALUE_INFINITE)
                rm.averageScore = value;
            else
                rm.averageScore = Value((value * w + rm.averageScore * (Scale - w)) / Scale);

            if (rm.meanSquaredScore == -VALUE_INFINITE * VALUE_INFINITE)
                rm.meanSquaredScore = value * std::abs(value);
            else
                rm.meanSquaredScore =
                  Value((v2 * w_mss + int64_t(rm.meanSquaredScore) * (Scale - w_mss)) / Scale);

            // PV move or new best move?
            if (moveCount == 1 || value > alpha)
            {
                rm.score = rm.uciScore = value;
                rm.selDepth            = selDepth;
                rm.unset_inexact();

                if (value >= beta)
                {
                    rm.inexactLower = true;
                    rm.uciScore     = beta;
                }
                else if (value <= alpha)
                {
                    rm.inexactUpper = true;
                    rm.uciScore     = alpha;
                }

                rm.pv.resize(1);

                assert((ss + 1)->pv);

                for (Move pvMove : *(ss + 1)->pv)
                    rm.pv.push_back(pvMove);

                // We record how often the best move has been changed in each iteration.
                // This information is used for time management. In MultiPV mode,
                // we must take care to only do this for the first PV line.
                if (moveCount > 1 && !pvIdx)
                    ++bestMoveChanges;
            }
            else
                // All other moves but the PV are set to the lowest value: this
                // is not a problem when sorting because the sort is stable and the
                // move position in the list is preserved -- just the PV is pushed up.
                rm.score = -VALUE_INFINITE;
        }

        // If we have an alternative move equal in value to the current bestmove,
        // we sometimes promote it to bestmove by pretending it just exceeds
        // alpha (but not beta).
        int inc = (value == bestValue && ss->ply + 2 >= rootDepth && (int(nodes) & 14) == 0
                   && !is_win(std::abs(value) + 1));

        if (value + inc > bestValue)
        {
            bestValue = value;

            if (value + inc > alpha)
            {
                bestMove = move;

                // Update PV even in fail-high case
                if (PvNode && !rootNode)
                    ss->pv->update(move, (ss + 1)->pv);

                if (value >= beta)
                {
                    // (*Scaler) Infrequent and small updates scale well
                    ss->cutoffCnt += (extension < 2) || PvNode;
                    assert(value >= beta);  // Fail high
                    break;
                }

                // Reduce other moves if we have found at least one score improvement
                if (depth > 3 && depth < 12 && !is_decisive(value))
                    depth -= 3;

                assert(depth > 0);
                alpha = value;  // Update alpha! Always alpha < beta
            }
        }

        // If the move is worse than some previously searched move,
        // remember it, to update its stats later.
        if (move != bestMove && moveCount <= SEARCHEDLIST_CAPACITY)
        {
            if (capture)
                capturesSearched.push_back(move);
            else
                quietsSearched.push_back(move);
        }
    }

    // Step 23. Check for mate and stalemate, otherwise update bestmove/countermove stats

    assert(moveCount || !ss->inCheck || excludedMove || !MoveList<LEGAL>(pos).size());

    // Adjust best value for fail high cases
    if (bestValue >= beta && !is_decisive(bestValue) && !is_decisive(alpha))
        bestValue = (bestValue * depth + beta) / (depth + 1);

    // All legal moves have been searched: if there are no legal moves, it
    // must be a mate or a stalemate (just a fail low score if we are in a
    // singular extension search).
    if (!moveCount)
        bestValue = excludedMove ? alpha : ss->inCheck ? mated_in(ss->ply) : VALUE_DRAW;

    // If there is a move that produces search value greater than alpha,
    // we update the stats of searched moves.
    else if (bestMove)
    {
        update_all_stats(pos, ss, *this, bestMove, prevSq, quietsSearched, capturesSearched, depth,
                         ttData.move, PvNode);
        if (!PvNode)
            ttMoveHistory << (bestMove == ttData.move ? 918 : -747);
    }

    // Bonus for prior quiet countermove that caused the fail low
    else if (!priorCapture && prevSq != SQ_NONE)
    {
        int bonusScale = -241;
        bonusScale -= (ss - 1)->statScore / 98;
        bonusScale += std::min(59 * depth, 420);
        bonusScale += 186 * ((ss - 1)->moveCount > 9);
        bonusScale += 142 * (!ss->inCheck && bestValue <= ss->staticEval - 106);
        bonusScale += 159 * (!(ss - 1)->inCheck && bestValue <= -(ss - 1)->staticEval - 68);

        bonusScale = std::max(bonusScale, 0);

        // scaledBonus ranges from 0 to roughly 2.3M, overflows happen for
        // multipliers larger than 900
        const int scaledBonus = std::min(150 * depth - 85, 1337) * bonusScale;

        update_continuation_histories(ss - 1, pos.piece_on(prevSq), prevSq,
                                      scaledBonus * 263 / 16384);

        mainHistory[~us][((ss - 1)->currentMove).raw()] << scaledBonus * 215 / 32768;

        if (type_of(pos.piece_on(prevSq)) != PAWN && ((ss - 1)->currentMove).type_of() != PROMOTION)
            sharedHistory.pawn_entry(pos)[pos.piece_on(prevSq)][prevSq] << scaledBonus * 324 / 8192;
    }

    // Bonus for prior capture countermove that caused the fail low
    else if (priorCapture && prevSq != SQ_NONE)
    {
        Piece capturedPiece = pos.captured_piece();
        assert(capturedPiece != NO_PIECE);
        captureHistory[pos.piece_on(prevSq)][prevSq][type_of(capturedPiece)] << 892;
    }

    if (PvNode)
        bestValue = std::min(bestValue, maxValue);

    // If no good move is found and the previous position was ttPv, then the previous
    // opponent move is probably good and the new position is added to the search tree.
    if (bestValue <= alpha)
        ss->ttPv = ss->ttPv || (ss - 1)->ttPv;

    // Step 24. Write gathered information in transposition table. Note that the
    // static evaluation is saved as it was before correction history.
    if (!excludedMove && !(rootNode && (pvIdx || rival)))
        ttWriter.write(posKey, value_to_tt(bestValue, ss->ply), ss->ttPv,
                       bestValue >= beta    ? BOUND_LOWER
                       : PvNode && bestMove ? BOUND_EXACT
                                            : BOUND_UPPER,
                       moveCount != 0 ? depth : std::min(MAX_PLY - 1, depth + 6), bestMove,
                       unadjustedStaticEval, tt.generation());

    // Adjust correction history if the best move is not a capture and
    // the error direction matches whether we are above/below bounds.
    if (!ss->inCheck && !(bestMove && pos.capture(bestMove))
        && (bestValue > ss->staticEval) == bool(bestMove))
    {
        auto bonus =
          std::clamp(int(bestValue - ss->staticEval) * depth * (bestMove ? 12 : 18) / 128,
                     -CORRECTION_HISTORY_LIMIT / 4, CORRECTION_HISTORY_LIMIT / 4);
        update_correction_history(pos, ss, *this, 1061 * bonus / 1024);
    }

    // The search is now complete
    assert(-VALUE_INFINITE < bestValue && bestValue < VALUE_INFINITE);
    return bestValue;
}


// Quiescence search function, which is called by the main search function with
// depth zero, or recursively with further decreasing depth. With depth <= 0, we
// "should" be using static eval only, but tactical moves may confuse the static eval.
// To fight this horizon effect, we implement this qsearch of tactical moves.
// See https://www.chessprogramming.org/Horizon_Effect
// and https://www.chessprogramming.org/Quiescence_Search
template<NodeType nodeType>
Value Search::Worker::qsearch(Position& pos, Stack* ss, Value alpha, Value beta) {

    static_assert(nodeType != Root);
    constexpr bool PvNode = nodeType == PV;

    assert(alpha >= -VALUE_INFINITE && alpha < beta && beta <= VALUE_INFINITE);
    assert(PvNode || (alpha == beta - 1));

    // Check if we have an upcoming move that draws by repetition
    if (alpha < VALUE_DRAW && pos.upcoming_repetition(ss->ply))
    {
        alpha = value_draw(nodes);
        if (alpha >= beta)
            return alpha;
    }

    PVMoves   pv;
    StateInfo st;

    Key   posKey;
    Move  move, bestMove;
    Value bestValue, value, futilityBase;
    bool  pvHit, givesCheck, capture;
    int   moveCount;

    // Step 1. Initialize node
    if (PvNode)
    {
        (ss + 1)->pv = &pv;
        ss->pv->clear();
    }

    bestMove    = Move::none();
    ss->inCheck = pos.checkers();
    moveCount   = 0;

    // Used to send selDepth info to GUI (selDepth counts from 1, ply from 0)
    if (PvNode && selDepth < ss->ply + 1)
        selDepth = ss->ply + 1;

    // Step 2. Check for an immediate draw or maximum ply reached
    if (pos.is_draw(ss->ply) || ss->ply >= MAX_PLY)
        return (ss->ply >= MAX_PLY && !ss->inCheck) ? evaluate(pos) : VALUE_DRAW;

    assert(0 <= ss->ply && ss->ply < MAX_PLY);

    // Step 3. Transposition table lookup
    posKey                         = pos.key();
    auto [ttHit, ttData, ttWriter] = tt.probe(posKey);

    ss->ttHit    = ttHit;
    ttData.move  = ttHit ? ttData.move : Move::none();
    ttData.value = ttHit ? value_from_tt(ttData.value, ss->ply, pos.rule50_count()) : VALUE_NONE;
    pvHit        = ttHit && ttData.is_pv;

    // At non-PV nodes we check for an early TT cutoff
    if (!PvNode && ttData.depth >= DEPTH_QS && is_valid(ttData.value)
        && (ttData.bound & (ttData.value >= beta ? BOUND_LOWER : BOUND_UPPER)))
        return ttData.value;

    // Step 4. Static evaluation of the position
    Value unadjustedStaticEval = VALUE_NONE;
    if (ss->inCheck)
        bestValue = futilityBase = -VALUE_INFINITE;
    else
    {
        const auto correctionValue = correction_value(*this, pos, ss);

        if (ss->ttHit)
        {
            // Never assume anything about values stored in TT
            unadjustedStaticEval = ttData.eval;

            if (!is_valid(unadjustedStaticEval))
                unadjustedStaticEval = evaluate(pos);

            ss->staticEval = bestValue =
              to_corrected_static_eval(unadjustedStaticEval, correctionValue);

            // ttValue can be used as a better position evaluation
            if (is_valid(ttData.value) && !is_decisive(ttData.value)
                && (ttData.bound & (ttData.value > bestValue ? BOUND_LOWER : BOUND_UPPER)))
                bestValue = ttData.value;
        }
        else
        {
            unadjustedStaticEval = evaluate(pos);
            ss->staticEval       = bestValue =
              to_corrected_static_eval(unadjustedStaticEval, correctionValue);
        }

        // Stand pat. Return immediately if static value is at least beta
        if (bestValue >= beta)
        {
            if (!is_decisive(bestValue))
                bestValue = (441 * bestValue + 583 * beta) / 1024;

            if (!ss->ttHit)
                ttWriter.write(posKey, VALUE_NONE, false, BOUND_LOWER, DEPTH_UNSEARCHED,
                               Move::none(), unadjustedStaticEval, tt.generation());
            return bestValue;
        }

        if (bestValue > alpha)
            alpha = bestValue;

        futilityBase = ss->staticEval + 306;
    }

    const PieceToHistory* contHist[] = {(ss - 1)->continuationHistory};

    Square prevSq = ((ss - 1)->currentMove).is_ok() ? ((ss - 1)->currentMove).to_sq() : SQ_NONE;

    // Initialize a MovePicker object for the current position, and prepare
    // to search the moves. We presently use two stages of move generator in
    // quiescence search: captures, or evasions only when in check.
    MovePicker mp(pos, ttData.move, DEPTH_QS, &mainHistory, &lowPlyHistory, &captureHistory,
                  contHist, &sharedHistory, ss->ply);

    // Step 5. Loop through all pseudo-legal moves until no moves remain
    // or a beta cutoff occurs.
    while ((move = mp.next_move()) != Move::none())
    {
        assert(move.is_ok());

        if (!pos.legal(move))
            continue;

        givesCheck = pos.gives_check(move);
        capture    = pos.capture_stage(move);

        moveCount++;

        // Step 6. Pruning
        if (!is_loss(bestValue))
        {
            // Futility pruning and moveCount pruning
            if (!givesCheck && move.to_sq() != prevSq && !is_loss(futilityBase)
                && move.type_of() != PROMOTION)
            {
                if (moveCount > 2)
                    continue;

                Value futilityValue = futilityBase + PieceValue[pos.piece_on(move.to_sq())];

                // If static eval + value of piece we are going to capture is
                // much lower than alpha, we can prune this move.
                if (futilityValue <= alpha)
                {
                    bestValue = std::max(bestValue, futilityValue);
                    continue;
                }

                // If static exchange evaluation is low enough, we can prune
                if (!pos.see_ge(move, alpha - futilityBase))
                {
                    bestValue = std::max(bestValue, std::min(alpha, futilityBase));
                    continue;
                }
            }

            // Skip non-captures
            if (!capture)
                continue;

            // Do not search moves with bad enough SEE values
            if (!pos.see_ge(move, -74))
                continue;
        }

        // Step 7. Make and search the move
        do_move(pos, move, st, givesCheck, ss);

        value = -qsearch<nodeType>(pos, ss + 1, -beta, -alpha);
        undo_move(pos, move);

        assert(value > -VALUE_INFINITE && value < VALUE_INFINITE);

        // Step 8. Check for a new best move
        if (value > bestValue)
        {
            bestValue = value;

            if (value > alpha)
            {
                bestMove = move;

                // Update pv even in fail-high case
                if (PvNode)
                    ss->pv->update(move, (ss + 1)->pv);

                if (value < beta)  // Update alpha here!
                    alpha = value;
                else
                    break;  // Fail high
            }
        }
    }

    // Step 9. Check for mate and stalemate
    // All legal moves have been searched. A special case: if we are
    // in check and no legal moves were found, it is checkmate.
    if (!moveCount)
    {
        if (ss->inCheck)  // Checkmate!
        {
            assert(!MoveList<LEGAL>(pos).size());
            return mated_in(ss->ply);  // Plies to mate from the root
        }

        // Only check for stalemate under specific conditions
        Color us = pos.side_to_move();
        if (!(pawn_single_push_bb(us, pos.pieces(us, PAWN)) & ~pos.pieces())
            && !pos.non_pawn_material(us) && type_of(pos.captured_piece()) >= KNIGHT
            && !MoveList<LEGAL>(pos).size())
            bestValue = VALUE_DRAW;
    }

    if (!is_decisive(bestValue) && bestValue > beta)
        bestValue = (462 * bestValue + 562 * beta) / 1024;

    // Step 10. Save gathered info in transposition table. The static evaluation
    // is saved as it was before adjustment by correction history.
    ttWriter.write(posKey, value_to_tt(bestValue, ss->ply), pvHit,
                   bestValue >= beta ? BOUND_LOWER : BOUND_UPPER, DEPTH_QS, bestMove,
                   unadjustedStaticEval, tt.generation());

    // The search is now complete
    assert(-VALUE_INFINITE < bestValue && bestValue < VALUE_INFINITE);
    return bestValue;
}

int Search::Worker::reduction(bool i, Depth d, int mn, int delta) const {
    int reductionScale = reductions[d] * reductions[mn];
    return reductionScale - delta * 577 / rootDelta + !i * reductionScale * 197 / 512 + 982;
}

// elapsed() returns the time elapsed since the search started. If the
// 'nodestime' option is enabled, it will return the count of nodes searched
// instead. This function is called to check whether the search should be
// stopped based on predefined thresholds like time limits or nodes searched.
TimePoint Search::Worker::elapsed() const {
    return main_manager()->tm.elapsed([this]() { return threads.nodes_searched(); });
}


// Evaluate the current position of the game tree, from the point of view of
// the side to move.
Value Search::Worker::evaluate(const Position& pos) {
    return Eval::evaluate(network[numaAccessToken], pos, accumulatorStacks[accNo], refreshTable,
                          optimism[pos.side_to_move()]);
}

namespace {

// Adjusts a mate or TB score from "plies to mate from the root" to
// "plies to mate from the current position". Standard scores are unchanged.
// The function is called before storing a value in the transposition table.
Value value_to_tt(Value v, int ply) { return is_win(v) ? v + ply : is_loss(v) ? v - ply : v; }


// Inverse of value_to_tt(): it adjusts a mate or TB score from the transposition
// table (which refers to the plies to mate/be mated from current position) to
// "plies to mate/be mated (TB win/loss) from the root". However, to avoid
// potentially false mate or TB scores related to the 50 moves rule and the
// graph history interaction, we return the highest non-TB score instead.
Value value_from_tt(Value v, int ply, int r50c) {

    if (!is_valid(v))
        return VALUE_NONE;

    // Handle TB win or better
    if (is_win(v))
    {
        // Downgrade a potentially false mate score
        if (is_mate(v) && VALUE_MATE - v > 100 - r50c)
            return VALUE_TB_WIN_IN_MAX_PLY - 1;

        // Downgrade a potentially false TB score
        if (VALUE_TB - v > 100 - r50c)
            return VALUE_TB_WIN_IN_MAX_PLY - 1;

        return v - ply;
    }

    // Handle TB loss or worse
    if (is_loss(v))
    {
        // Downgrade a potentially false mate score
        if (is_mated(v) && VALUE_MATE + v > 100 - r50c)
            return VALUE_TB_LOSS_IN_MAX_PLY + 1;

        // Downgrade a potentially false TB score
        if (VALUE_TB + v > 100 - r50c)
            return VALUE_TB_LOSS_IN_MAX_PLY + 1;

        return v + ply;
    }

    return v;
}


// Updates stats at the end of search() when a bestMove is found
void update_all_stats(const Position& pos,
                      Stack*          ss,
                      Search::Worker& workerThread,
                      Move            bestMove,
                      Square          prevSq,
                      SearchedList&   quietsSearched,
                      SearchedList&   capturesSearched,
                      Depth           depth,
                      Move            ttMove,
                      bool            PvNode) {

    CapturePieceToHistory& captureHistory = workerThread.captureHistory;
    Piece                  movedPiece     = pos.moved_piece(bestMove);
    PieceType              capturedPiece;

    int bonus =
      std::min(133 * depth - 81, 1487) + 364 * (bestMove == ttMove) + (ss - 1)->statScore / 28;
    int malus = std::min(968 * depth - 235, 2244);

    if (!PvNode)
        // Important: don't remove the cast to a 64-bit number else the multiplication
        // can overflow on 32-bit platforms which would change the bench signature
        bonus += int(bonus * u64(quietsSearched.size() + capturesSearched.size()) / 256);

    if (!pos.capture_stage(bestMove))
    {
        update_quiet_histories(pos, ss, workerThread, bestMove, bonus * 899 / 1024);

        // Decrease stats for all non-best quiet moves
        int actualMalus = malus * 1159 / 1024;
        for (Move move : quietsSearched)
        {
            actualMalus = actualMalus * 921 / 1024;
            update_quiet_histories(pos, ss, workerThread, move, -actualMalus);
        }
    }
    else
    {
        // Increase stats for the best move in case it was a capture move
        capturedPiece = type_of(pos.piece_on(bestMove.to_sq()));
        captureHistory[movedPiece][bestMove.to_sq()][capturedPiece] << bonus * 1427 / 1024;
    }

    // Extra penalty for a quiet early move that was not a TT move in
    // previous ply when it gets refuted.
    if (prevSq != SQ_NONE && ((ss - 1)->moveCount == 1 + (ss - 1)->ttHit) && !pos.captured_piece())
        update_continuation_histories(ss - 1, pos.piece_on(prevSq), prevSq, -malus * 713 / 1024);

    // Decrease stats for all non-best capture moves
    for (Move move : capturesSearched)
    {
        movedPiece    = pos.moved_piece(move);
        capturedPiece = type_of(pos.piece_on(move.to_sq()));
        captureHistory[movedPiece][move.to_sq()][capturedPiece] << -malus * 1489 / 1024;
    }
}


// Updates the continuation histories for the move pairs formed by
// the current move and the moves played in previous plies.
void update_continuation_histories(Stack* ss, Piece pc, Square to, int bonus) {
    static constexpr std::array<ConthistBonus, 6> conthist_bonuses = {
      {{1, 520}, {2, 390}, {3, 145}, {4, 251}, {5, 66}, {6, 209}}};

    // Multipliers for positive history consistency
    constexpr int CMHCMultipliers[] = {94, 103, 110, 106, 119, 126, 121};
    int           positiveCount     = 0;

    for (const auto [i, weight] : conthist_bonuses)
    {
        // Only update the first 2 continuation histories if we are in check
        if (ss->inCheck && i > 2)
            break;

        if (((ss - i)->currentMove).is_ok())
        {
            auto& historyEntry = (*(ss - i)->continuationHistory)[pc][to];
            if (historyEntry > 0)
                positiveCount++;

            int multiplier = CMHCMultipliers[positiveCount];
            historyEntry << bonus * weight * multiplier / 65536 + 73 * (i < 2);
        }
    }
}

// Updates move sorting heuristics

void update_quiet_histories(
  const Position& pos, Stack* ss, Search::Worker& workerThread, Move move, int bonus) {

    Color us = pos.side_to_move();
    workerThread.mainHistory[us][move.raw()] << bonus;  // Untuned to prevent duplicate effort

    if (ss->ply < LOW_PLY_HISTORY_SIZE)
        workerThread.lowPlyHistory[ss->ply][move.raw()] << bonus * 712 / 1024;

    update_continuation_histories(ss, pos.moved_piece(move), move.to_sq(), bonus * 750 / 1024);

    workerThread.sharedHistory.pawn_entry(pos)[pos.moved_piece(move)][move.to_sq()]
      << bonus * (bonus > -4 ? 1104 : 459) / 1024;
}
}

// When playing with strength handicap, choose the best move among a set of
// RootMoves using a statistical rule dependent on 'level'.
// Idea by Heinz van Saanen.
Move Skill::pick_best(const RootMoves& rootMoves, usize multiPV) {
    static PRNG rng(now());  // PRNG sequence should be non-deterministic

    // With tablebases at the root, rootMoves are ordered by tbRank rather
    // than by score, so compute the score range explicitly to keep 'delta'
    // non-negative.
    Value topScore = rootMoves[0].score;
    Value minScore = rootMoves[0].score;
    for (usize i = 1; i < multiPV; ++i)
    {
        topScore = std::max(topScore, rootMoves[i].score);
        minScore = std::min(minScore, rootMoves[i].score);
    }
    int    delta    = std::min(topScore - minScore, int(PawnValue));
    int    maxScore = -VALUE_INFINITE;
    double weakness = 120 - 2 * level;

    // Choose best move. For each move score we add two terms dependent on
    // weakness. One is deterministic and bigger for weaker levels, and one
    // is random. Then we choose the move with the resulting highest score.
    for (usize i = 0; i < multiPV; ++i)
    {
        // This is our magic formula
        int push = int(weakness * int(topScore - rootMoves[i].score)
                       + delta * (rng.rand<unsigned>() % int(weakness)))
                 / 128;

        if (rootMoves[i].score + push >= maxScore)
        {
            maxScore = rootMoves[i].score + push;
            best     = rootMoves[i].pv[0];
        }
    }

    return best;
}

// Function to detect when we are out of available time and stop the search,
// and to print debug info.
void SearchManager::check_time(Search::Worker& worker) {

    if (--callsCnt > 0)
        return;

    // When using nodes, ensure checking rate is not lower than 0.1% of nodes
    callsCnt = worker.limits.nodes ? std::min(512, int(worker.limits.nodes / 1024)) : 512;

    static TimePoint lastInfoTime = now();

    TimePoint elapsed = tm.elapsed([&worker]() { return worker.threads.nodes_searched(); });
    TimePoint tick    = worker.limits.startTime + elapsed;

    if (tick - lastInfoTime >= 1000)
    {
        lastInfoTime = tick;
        dbg_print();
    }

    // We should not stop pondering until told so by the GUI
    if (ponder)
        return;

    if ((worker.limits.use_time_management() && (elapsed > tm.maximum() || stopOnPonderhit))
        || (worker.limits.movetime && elapsed >= worker.limits.movetime)
        || (worker.limits.nodes && worker.threads.nodes_searched() >= worker.limits.nodes))
        worker.threads.stop = true;
}

// Used to correct and extend PVs for moves that have a TB (but not a mate) score.
// Keeps the search based PV for as long as it is verified to maintain the game
// outcome, truncates afterwards. Finally, extends to mate the PV, providing a
// possible continuation (but not a proven mating line).
void syzygy_extend_pv(const OptionsMap&         options,
                      const Search::LimitsType& limits,
                      Position&                 pos,
                      RootMove&                 rootMove,
                      Value&                    v,
                      const usize               multiPV) {

    auto t_start      = std::chrono::steady_clock::now();
    int  moveOverhead = int(options["Move Overhead"]);
    bool rule50       = bool(options["Syzygy50MoveRule"]);

    // Do not use more than moveOverhead / 2 ms, if time management is active.
    // Under 'nodestime' the pos.do_move() calls come for free.
    auto time_abort = [&t_start, &moveOverhead, &limits, &multiPV]() -> bool {
        auto t_end = std::chrono::steady_clock::now();
        return !limits.npmsec && limits.use_time_management()
            && 2 * multiPV * std::chrono::duration<double, std::milli>(t_end - t_start).count()
                 >= moveOverhead;
    };

    if (time_abort())
        return;

    std::list<StateInfo> sts;

    // Step 0, do the rootMove, no correction allowed, as needed for MultiPV in TB
    auto& stRoot = sts.emplace_back();
    pos.do_move(rootMove.pv[0], stRoot);
    int ply = 1;

    // Step 1, walk the PV to the last position in TB with correct decisive score
    while (usize(ply) < rootMove.pv.size())
    {
        Move& pvMove = rootMove.pv[ply];

        RootMoves legalMoves;
        for (const auto& m : MoveList<LEGAL>(pos))
            legalMoves.emplace_back(m);

        TB::Config config = TB::rank_root_moves(options, pos, legalMoves, false, time_abort);
        RootMove&  rm     = *std::find(legalMoves.begin(), legalMoves.end(), pvMove);

        if (legalMoves[0].tbRank != rm.tbRank)
            break;

        ply++;

        auto& st = sts.emplace_back();
        pos.do_move(pvMove, st);

        // Do not allow for repetitions or drawing moves along the PV in TB regime
        if (config.rootInTB && ((rule50 && pos.is_draw(ply)) || pos.is_repetition(ply)))
        {
            pos.undo_move(pvMove);
            ply--;
            break;
        }

        // Full PV shown will thus be validated and end in TB. If we cannot
        // validate the full PV in time, we do not show it.
        if (config.rootInTB && time_abort())
            break;
    }

    // Resize the PV to the correct part
    rootMove.pv.resize(ply);

    // Step 2, now extend the PV to mate, as if the user explored syzygy-tables.info
    // using top ranked moves (minimal DTZ), which gives optimal mates only for simple
    // endgames e.g. KRvK.
    while (!(rule50 && pos.is_draw(0)))
    {
        if (time_abort())
            break;

        RootMoves legalMoves;
        for (const auto& m : MoveList<LEGAL>(pos))
        {
            auto&     rm = legalMoves.emplace_back(m);
            StateInfo tmpSI;
            pos.do_move(m, tmpSI);
            // Give a score of each move to break DTZ ties restricting opponent
            // mobility, but not giving the opponent a capture.
            for (const auto& mOpp : MoveList<LEGAL>(pos))
                rm.tbRank -= pos.capture(mOpp) ? 100 : 1;
            pos.undo_move(m);
        }

        // Mate found
        if (legalMoves.empty())
            break;

        // Sort moves according to their above assigned rank.
        // This will break ties for moves with equal DTZ in rank_root_moves.
        std::stable_sort(
          legalMoves.begin(), legalMoves.end(),
          [](const Search::RootMove& a, const Search::RootMove& b) { return a.tbRank > b.tbRank; });

        // The winning side tries to minimize DTZ, the losing side maximizes it
        TB::Config config = TB::rank_root_moves(options, pos, legalMoves, true, time_abort);

        // If DTZ is not available we might not find a mate, so we bail out
        if (!config.rootInTB || config.cardinality > 0)
            break;

        ply++;

        Move& pvMove = legalMoves[0].pv[0];
        rootMove.pv.push_back(pvMove);
        auto& st = sts.emplace_back();
        pos.do_move(pvMove, st);
    }

    // Finding a draw in this function is an exceptional case, that cannot happen when rule50 is false or
    // during engine game play, since we have a winning score, and play correctly
    // with TB support. However, it can be that a position is draw due to the 50 move
    // rule if it has been reached on the board with a non-optimal 50 move counter
    // (e.g. 8/8/6k1/3B4/3K4/4N3/8/8 w - - 54 106 ) which TB with dtz counter rounding
    // cannot always correctly rank. See also
    // https://github.com/official-stockfish/Stockfish/issues/5175#issuecomment-2058893495
    // We adjust the score to match the found PV. Note that a TB loss score can be
    // displayed if the engine did not find a drawing move yet, but eventually search
    // will figure it out (e.g. 1kq5/q2r4/5K2/8/8/8/8/7Q w - - 96 1 )
    if (pos.is_draw(0))
        v = VALUE_DRAW;

    // Undo the PV moves
    for (usize i = rootMove.pv.size(); i > 0; --i)
        pos.undo_move(rootMove.pv[i - 1]);

    // Inform if we couldn't get a full extension in time
    if (time_abort())
        sync_cout
          << "info string Syzygy based PV extension requires more time, increase Move Overhead as needed."
          << sync_endl;
}

void SearchManager::output_pv(Search::Worker&           worker,
                              ThreadPool&               threads,
                              const TranspositionTable& tt,
                              Depth                     depth) {

    const auto nodes     = threads.nodes_searched();
    auto&      rootMoves = worker.rootMoves;
    auto&      pos       = worker.rootPos;
    usize      multiPV   = std::min(usize(worker.options["MultiPV"]), rootMoves.size());
    u64        tbHits    = threads.tb_hits() + (worker.tbConfig.rootInTB ? rootMoves.size() : 0);

    for (usize i = 0; i < multiPV; ++i)
    {
        bool usePreviousScore = rootMoves[i].score == -VALUE_INFINITE;

        if (depth == 1 && usePreviousScore && i > 0)
            continue;

        Depth d = usePreviousScore ? std::max(1, depth - 1) : depth;
        Value v = usePreviousScore ? rootMoves[i].previousScore : rootMoves[i].uciScore;

        if (v == -VALUE_INFINITE)
            v = VALUE_ZERO;

        bool isTBScore = worker.tbConfig.rootInTB && !is_mate_or_mated(v);
        v              = isTBScore ? rootMoves[i].tbScore : v;

        // Potentially correct and extend the PV, and in exceptional cases v.
        // Previous PVs have already been extended. Inexact flags indicate an unreliable PV.
        if (is_decisive(v) && !is_mate_or_mated(v) && !usePreviousScore
            && (!rootMoves[i].is_inexact() || isTBScore))
            syzygy_extend_pv(worker.options, worker.limits, pos, rootMoves[i], v, multiPV);

        std::string pv;
        for (Move m : usePreviousScore ? rootMoves[i].previousPV : rootMoves[i].pv)
            pv += UCIEngine::move(m, pos.is_chess960()) + " ";

        // Remove last whitespace
        if (!pv.empty())
            pv.pop_back();

        auto wdl = worker.options["UCI_ShowWDL"] ? UCIEngine::wdl(v, pos) : "";

        // Scores cannot be both exact and inexact
        assert(!(rootMoves[i].inexactLower && rootMoves[i].inexactUpper));
        auto bound = rootMoves[i].inexactLower ? "lowerbound"
                   : rootMoves[i].inexactUpper ? "upperbound"
                                               : "";

        std::string boundText = bound;
        if (i == 0 && multiPV == 1)
        {
            const int cp = is_decisive(v) ? (v > 0 ? 30000 : -30000) : UCIEngine::to_cp(v, pos);
            if (depth > 1)
                threads.cageBoard.score = cp, threads.cageBoard.favourite[0] = rootMoves[0].pv[0];
            if (threads.cageBoard.beats(v, pos))
            {
                std::lock_guard<std::mutex> guard(threads.cageBoard.m);
                const int unit = std::max(1, UCIEngine::to_cp(Value(1000), pos));
                v = Value(std::max(cp, threads.cageBoard.goal) * 1000 / unit), pv = threads.cageBoard.line, boundText = "";
            }
        }

        InfoFull info;

        info.depth    = d;
        info.selDepth = rootMoves[i].selDepth;
        info.multiPV  = i + 1;
        info.score    = {v, pos};
        info.wdl      = wdl;

        // TB and previous scores are exact, even though their flags may say otherwise
        if (!(isTBScore || usePreviousScore))
            info.bound = boundText;

        TimePoint time = std::max(TimePoint(1), tm.elapsed_time());
        info.timeMs    = time;
        info.nodes     = nodes;
        info.nps       = nodes * 1000 / time;
        info.tbHits    = tbHits;
        info.pv        = pv;
        info.hashfull  = tt.hashfull();

        updates.onUpdateFull(info);
    }
}

// Called in case we have no ponder move before exiting the search,
// for instance, in case we stop the search during a fail high at root.
// We try hard to have a ponder move to return to the GUI, otherwise
// in case of 'ponder on' we have nothing to think about.
bool RootMove::extract_ponder_from_tt(const TranspositionTable& tt, Position& pos) {

    assert(pv.size() == 1 && pv[0] != Move::none());

    StateInfo st;
    pos.do_move(pv[0], st, &tt);

    if (!pos.is_draw(1))
    {
        auto [ttHit, ttData, ttWriter] = tt.probe(pos.key());
        if (ttHit && MoveList<LEGAL>(pos).contains(ttData.move))
            pv.push_back(ttData.move);
    }

    pos.undo_move(pv[0]);
    return pv.size() > 1;
}


}  // namespace Stockfish
