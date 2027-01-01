// Cagefish "save" search (idea: nour). Included by search.cpp.
//
// Used only when the normal search says that the side to move is losing. The question is not
// "which move loses slowest" but "can we force a draw by giving everything away": get rid of
// every man that can still move, lock the own king in, and leave the opponent the choice between
// stalemate, a repetition, or giving the material back.
//
// It is a proof-number search. A line is cheap when the opponent has few replies (checks!) and
// when little is missing to a stalemate of our own side, no matter how much material it costs.
// So sacrifices are never a rule: a sacrifice is only played when EVERY reply, also every way of
// declining it, ends in a draw. If that cannot be shown, the search says nothing.

struct Search::Worker::SaveTree {
    static constexpr u32 INF = 1u << 28;
    enum Leaf : u8 { OPEN, EXACT, JUDGED, VERIFIED, DISTRUST };
    struct Kid {
        Move move;
        u32  id;
    };
    struct Node {
        Key  key;
        u32  phi = 1, delta = 1;  // cost for the side to move to get its way, and for the other side
        u32  first    = 0;
        u16  count    = 0;
        u8   leaf     = OPEN;
        u32  level    = 0;  // nodes of the look that confirmed a judged end
        bool expanded = false, ours = false, onPath = false;
        // For our side: draw shown / draw impossible
        bool saved() const { return ours ? phi == 0 : delta == 0; }
        bool lost() const { return ours ? delta == 0 : phi == 0; }
        void set(bool save) {
            const bool moverHappy = save == ours;
            phi = moverHappy ? 0 : INF, delta = moverHappy ? INF : 0;
        }
    };
    std::vector<Node>            n;
    std::vector<Kid>             kids;
    std::unordered_map<Key, u32> id;
    Color                        us = WHITE;
    struct Claim {
        int               size = 0, judged = 0, depth = 0;
        bool              final = false;
        std::vector<Move> line;
        std::unordered_map<Key, Move> plan;  // our answer in every position of the proof
    } claim;

    void clear(Color c) {
        n.clear(), kids.clear(), id.clear(), claim = {};
        us = c;
    }
    std::pair<u32, bool> add(Key k, bool ours) {
        auto [it, fresh] = id.try_emplace(k, u32(n.size()));
        if (fresh)
        {
            n.emplace_back();
            n.back().key = k, n.back().ours = ours;
        }
        return {it->second, fresh};
    }
};

// What is still missing until our side cannot move at all?
int Search::Worker::save_freedom(const Position& pos, Color us) const {

    using namespace Attacks;
    const Square   ksq  = pos.square<KING>(us);
    const Bitboard all  = pos.pieces(), own = pos.pieces(us), pins = pos.blockers_for_king(us);
    int            cost = 0, movers = 0;

    Bitboard b = attacks_bb<KING>(ksq) & ~own;
    while (b)
        cost += so.king * !pos.attackers_to_exist(pop_lsb(b), all ^ ksq, ~us);

    b = own ^ ksq;
    while (b)
    {
        const Square    s  = pop_lsb(b);
        const PieceType pt = type_of(pos.piece_on(s));
        Bitboard        to;
        if (pt == PAWN)
        {
            to = attacks_bb<PAWN>(s, us) & (pos.pieces(~us) | (pos.ep_square() != SQ_NONE ? square_bb(pos.ep_square()) : 0));
            const Square up = s + pawn_push(us);
            if (!(all & up))
                to |= up;
        }
        else
            to = attacks_bb(pt, s, all) & ~own;
        if (pins & s)
            to &= line_bb(ksq, s);
        if (to)
            cost += pt == PAWN ? so.pawn : so.piece, movers += pt == PAWN ? 9 : 1;
    }
    // Everything is locked but one piece: it can offer itself again and again (a "mad" piece)
    if (movers == 1 && cost == so.piece)
        return so.mad;
    return cost;
}

// First look at a position (the move that leads to it has been made)
void Search::Worker::save_first_look(SaveTree& t, u32 i, Position& pos, Stack* ss) {

    auto&                 x = t.n[i];
    const MoveList<LEGAL> moves(pos);
    if (!moves.size())
    {
        // Mated, or stalemate on either side
        x.set(!pos.checkers() || !x.ours), x.leaf = SaveTree::EXACT;
        return;
    }
    if (pos.count<ALL_PIECES>() == 2
        || (pos.count<ALL_PIECES>() == 3 && (pos.pieces(KNIGHT) | pos.pieces(BISHOP))))
    {
        x.set(true), x.leaf = SaveTree::EXACT;
        return;
    }
    const int missing = save_freedom(pos, t.us);
    if (x.ours)
    {
        // Did the opponent have to give the material back?
        const Value lim = save_goal(pos);
        Value       v   = qsearch<NonPV>(pos, ss, lim - 1, lim);
        if (v >= lim)
            v = std::min(v, search<NonPV>(pos, ss, lim - 1, lim, so.confirm, false));
        if (v >= lim)
        {
            if (!threads.stop)
                x.set(true), x.leaf = SaveTree::JUDGED;
            return;
        }
        x.phi   = 1 + missing * so.scale / 16;
        x.delta = 1 + u32(moves.size()) / so.own;
        return;
    }
    // Their turn. With our side locked in, only the replies that let us out count
    int replies = int(moves.size());
    if (missing <= so.locked)
    {
        StateInfo st;
        replies = 0;
        for (const auto& m : moves)
        {
            pos.do_move(m, st, nullptr);
            ++nodes;
            replies += pos.checkers() || MoveList<LEGAL>(pos).size();
            pos.undo_move(m);
        }
        if (!replies)
        {
            x.set(true), x.leaf = SaveTree::EXACT;
            return;
        }
    }
    x.phi   = 1;
    x.delta = std::max(1, replies * so.reply / 16 + missing * so.scale / 16);
}

Value Search::Worker::save_goal(const Position& pos) const {
    const int unit = std::max(1, UCIEngine::to_cp(Value(1000), pos));
    return Value(std::clamp(so.goal * 1000 / unit, -8000, 8000));
}

void Search::Worker::save_visit(SaveTree& t, u32 i, Position& pos, Stack* ss, u32 phiLimit, u32 deltaLimit) {

    constexpr u32 INF = SaveTree::INF;
    StateInfo     st;

    if (!t.n[i].expanded)
    {
        const MoveList<LEGAL> moves(pos);
        const u32             first = u32(t.kids.size());
        const bool            ours  = t.n[i].ours;
        for (const auto& m : moves)
            t.kids.push_back({m, 0});
        for (u32 k = 0; k < moves.size(); ++k)
        {
            const Move m = t.kids[first + k].move;
            do_move(pos, m, st, nullptr);
            (ss + 1)->ply        = ss->ply + 1;
            const auto [id, fresh] = t.add(pos.raw_key(), !ours);
            t.kids[first + k].id = id;
            if (fresh)
                save_first_look(t, id, pos, ss + 1);
            undo_move(pos, m);
        }
        t.n[i].first = first, t.n[i].count = u16(moves.size()), t.n[i].expanded = true;
    }

    const u32 first = t.n[i].first, count = t.n[i].count;
    const u32 breadth = t.n[i].ours ? 16 : so.breadth;  // how much each further reply counts
    t.n[i].onPath = true;
    while (true)
    {
        u32 phi = INF, second = INF, hard = 0, open = 0, best = 0;
        for (u32 k = first; k < first + count; ++k)
        {
            const auto& c    = t.n[t.kids[k].id];
            u32         cPhi = c.phi, cDelta = c.delta;
            if (c.onPath && !c.lost())  // going round in circles is a draw
                cPhi = c.ours ? 0 : INF, cDelta = c.ours ? INF : 0;
            else if (ss->ply + 1 >= so.depth && !c.saved())
                cPhi = c.ours ? INF : 0, cDelta = c.ours ? 0 : INF;
            if (cDelta < phi)
                second = phi, phi = cDelta, best = k;
            else if (cDelta < second)
                second = cDelta;
            if (cPhi)
                ++open, hard = std::max(hard, cPhi);
        }
        u32 delta = hard >= INF ? INF : open ? hard + (open - 1) * breadth / 16 : 0;
        if (phi == 0)
            delta = INF;
        if (delta == 0)
            phi = INF;
        t.n[i].phi = phi, t.n[i].delta = delta;
        if (phi >= phiLimit || delta >= deltaLimit || threads.stop || nodes >= cageLimit || t.n.size() >= so.maxTree)
            break;
        const u32 childDelta = std::min(phiLimit, second >= INF ? INF : second + 1 + second * so.eps / 100);
        const u32 childPhi   = deltaLimit >= INF ? INF : deltaLimit - (open - 1) * breadth / 16;
        const auto kid       = t.kids[best];
        do_move(pos, kid.move, st, nullptr);
        (ss + 1)->ply = ss->ply + 1;
        save_visit(t, kid.id, pos, ss + 1, childPhi, childDelta);
        undo_move(pos, kid.move);
    }
    t.n[i].onPath = false;
}

// Stockfish's opinion as if this were a position of its own: iterative deepening with an open window.
// (A closed window lets null moves and margins cut away the quiet attacks that studies are made of.)
Value Search::Worker::save_judge(Position& pos, Stack* ss, int budget) {

    PVMoves    pv;
    const u64  until = u64(nodes) + budget;
    const auto oldDelta = rootDelta;
    const auto oldDepth = rootDepth;
    Value      last  = VALUE_ZERO;
    for (int d = 1; d < 60 && u64(nodes) < until && !threads.stop; ++d)
    {
        int   delta = d < 4 || is_decisive(last) ? 2 * VALUE_INFINITE : 15;
        Value alpha = Value(std::max(last - delta, -int(VALUE_INFINITE)));
        Value beta  = Value(std::min(last + delta, int(VALUE_INFINITE)));
        Value v;
        rootDepth = d;
        while (true)
        {
            ss->pv    = &pv;
            rootDelta = beta - alpha;
            v         = search<PV>(pos, ss, alpha, beta, d, false);
            if (threads.stop)
                break;
            delta *= 3;
            if (v <= alpha && alpha > -VALUE_INFINITE)
                beta = Value((alpha + beta) / 2), alpha = Value(std::max(v - delta, -int(VALUE_INFINITE)));
            else if (v >= beta && beta < VALUE_INFINITE)
                beta = Value(std::min(v + delta, int(VALUE_INFINITE)));
            else
                break;
        }
        if (threads.stop)
            break;
        last = v;
        if (is_decisive(v) && d > 12)
            break;
        // Far on the good side: the opponent has thrown something away, a shorter look will do
        if (d >= 8 && v >= 4 * PawnValue && u64(nodes) + budget * 7 / 8 >= until)
            break;
    }
    rootDelta = oldDelta, rootDepth = oldDepth;
    return last;
}

// The search claims a draw. Go through everything the opponent can do against it: our side has one
// answer in every position, all replies are followed, and each end must be a stalemate, a known
// position (a circle) or a position that a deeper look by Stockfish, without the path that led
// there, calls a draw too. Returns the number of positions, 0 when the claim does not hold.
int Search::Worker::save_verify(SaveTree& t, const Position& root, Stack* ss, int depth, int& judged, std::unordered_map<Key, Move>& plan) {

    judged = 0, plan.clear();

    struct Item {
        u32         id;
        std::string fen;
    };
    std::vector<Item> walk{{0, root.fen()}};
    std::vector<bool> seen(t.n.size(), false);
    seen[0]  = true;
    bool ok  = true;
    for (usize w = 0; w < walk.size(); ++w)
    {
        const u32 i = walk[w].id;
        auto&     x = t.n[i];
        if (x.leaf == SaveTree::EXACT)
            continue;
        if (x.leaf == SaveTree::VERIFIED && ++judged && int(x.level) >= depth)
            continue;
        Position  pos;
        StateInfo st0, st;
        pos.set(walk[w].fen, root.is_chess960(), &st0);
        if (x.leaf == SaveTree::JUDGED || x.leaf == SaveTree::VERIFIED)
        {
            judged += x.leaf == SaveTree::JUDGED;
            const Value lim = save_goal(pos);
            accNo           = 1;
            accumulatorStacks[accNo].reset();
            const Value v = save_judge(pos, ss, depth);
            if (so.trace)
                sync_cout << "info string judge " << pos.fen() << " " << int(v) << " limit " << int(lim) << " with " << depth << sync_endl;
            accNo         = 0;
            if (threads.stop)
                return 0;
            if (v >= lim)
            {
                x.leaf = SaveTree::VERIFIED, x.level = u32(depth);
                continue;
            }
            x.leaf = SaveTree::DISTRUST, x.phi = 2 + save_freedom(pos, t.us) * so.scale / 16, x.delta = 2;
            ok     = false;
            continue;
        }
        u32  from = x.first, to = x.first + x.count;
        bool fits = x.expanded && x.saved();
        if (fits && x.ours)
        {
            // Prefer an answer that is already part of the set, then an exact one
            u32 pick = to;
            int top  = -1;
            for (u32 k = from; k < to; ++k)
            {
                const auto& c = t.n[t.kids[k].id];
                if (!c.saved())
                    continue;
                const int v = (c.leaf == SaveTree::EXACT) * 4 + seen[t.kids[k].id] * 2;
                if (v > top)
                    top = v, pick = k;
            }
            fits = pick < to;
            from = pick, to = pick + 1;
            if (fits)
                plan[x.key] = t.kids[pick].move;
        }
        if (fits && !x.ours)
            for (u32 k = from; k < to; ++k)
                fits &= t.n[t.kids[k].id].saved();
        if (!fits)
        {
            // Was only a draw because of a circle that has been broken since
            x.phi = x.delta = 1;
            ok              = false;
            continue;
        }
        for (u32 k = from; k < to; ++k)
        {
            const auto kid = t.kids[k];
            if (seen[kid.id])
                continue;
            seen[kid.id] = true;
            pos.do_move(kid.move, st, nullptr);
            walk.push_back({kid.id, pos.fen()});
            pos.undo_move(kid.move);
        }
    }
    if (ok)
        return int(walk.size());
    // Everything that rested on the wrong claim has to be worked out again
    for (const auto& w : walk)
        if (t.n[w.id].expanded && t.n[w.id].saved())
            t.n[w.id].phi = t.n[w.id].delta = 1;
    return 0;
}

// Works on the question until `cageLimit`. A claim is not believed at once: as long as there is time
// the ends that rest on Stockfish's judgment are searched deeper and deeper, and the first one that
// breaks takes the claim back. `t.claim` holds what is left standing.
void Search::Worker::save_run(SaveTree& t, Stack* ss) {

    if (t.n.empty())
        t.add(rootPos.raw_key(), true);
    while (!threads.stop && nodes < cageLimit && t.n.size() < so.maxTree && !t.n[0].lost() && !t.claim.final)
    {
        if (!t.n[0].saved())
        {
            t.claim = {};
            save_visit(t, 0, rootPos, ss, SaveTree::INF, SaveTree::INF);
            continue;
        }
        const int depth  = t.claim.size ? t.claim.depth * so.step : so.verify;
        int       judged = 0;
        std::unordered_map<Key, Move> plan;
        const int size = save_verify(t, rootPos, holdStack, depth, judged, plan);
        if (size)
            t.claim = {size, judged, depth, !judged || depth >= so.maxVerify, save_line(t), std::move(plan)};
        else if (!threads.stop)
            t.claim = {};
    }
}

std::vector<Move> Search::Worker::save_line(const SaveTree& t) const {
    std::vector<Move> pv;
    std::vector<bool> seen(t.n.size(), false);
    u32               i = 0;
    while (t.n[i].expanded && !seen[i] && pv.size() < 60)
    {
        seen[i]   = true;
        u32  pick = 0;
        int  top  = -1;
        for (u32 k = t.n[i].first; k < t.n[i].first + t.n[i].count; ++k)
        {
            const auto& c = t.n[t.kids[k].id];
            if (!c.saved())
                continue;
            // Our side: the shortest way. Their side: the reply that takes the most work to answer
            const int v = t.n[i].ours ? (c.leaf == SaveTree::EXACT) * 2 + !seen[t.kids[k].id] : int(c.expanded) * 2 + !seen[t.kids[k].id];
            if (v > top)
                top = v, pick = k;
        }
        if (top < 0)
            break;
        pv.push_back(t.kids[pick].move);
        i = t.kids[pick].id;
    }
    return pv;
}

void Search::Worker::read_save_options() {
    so.goal = int(options["SaveGoal"]), so.confirm = int(options["SaveConfirm"]), so.verify = int(options["SaveVerify"]);
    so.king = int(options["SaveKing"]), so.piece = int(options["SavePiece"]), so.pawn = int(options["SavePawn"]);
    so.scale = int(options["SaveScale"]), so.reply = int(options["SaveReply"]), so.own = int(options["SaveOwn"]);
    so.locked = int(options["SaveLocked"]), so.depth = int(options["SaveDepth"]), so.eps = int(options["SaveEps"]);
    so.step = int(options["SaveStep"]), so.maxVerify = int(options["SaveMaxVerify"]);
    so.publish = int(options["SavePublish"]), so.trace = int(options["SaveTrace"]);
    so.mad = int(options["SaveMad"]), so.breadth = int(options["SaveBreadth"]);
    so.maxTree = 3000000;
}

// "go nodes N" with SaveMode on: only this search, one thread, for tests
void Search::Worker::save_search() {

    static SaveTree t;
    Stack           stack[MAX_PLY + 10] = {}, second[MAX_PLY + 10];
    Stack*          ss = cage_prepare(stack);
    std::copy(std::begin(stack), std::end(stack), std::begin(second));
    holdStack = second + 8;
    read_save_options();
    t.clear(rootPos.side_to_move());
    cageLimit         = limits.nodes ? u64(limits.nodes) : ~u64(0);
    save_run(t, ss);
    const auto& c = t.claim;
    std::string line;
    for (Move m : c.line)
        line += " " + UCIEngine::move(m, rootPos.is_chess960());
    // Without a proof: the move that looks closest to one
    u32 pick = t.n[0].first;
    for (u32 k = pick; k < t.n[0].first + t.n[0].count; ++k)
        if (t.n[t.kids[k].id].delta < t.n[t.kids[pick].id].delta)
            pick = k;
    sync_cout << "info string save " << (c.size ? "draw" : t.n[0].lost() ? "refuted" : "open") << " size " << c.size
              << " judged " << c.judged << " depth " << c.depth << " cost " << t.n[0].phi << " against " << t.n[0].delta
              << " tree " << t.n.size() << " nodes " << u64(nodes) << " line" << line << sync_endl;
    main_manager()->updates.onBestmove(UCIEngine::move(c.size             ? c.line[0]
                                                       : t.n[0].expanded ? t.kids[pick].move
                                                                         : rootMoves[0].pv[0],
                                                       false),
                                       "");
}
