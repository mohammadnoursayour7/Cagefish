package main

// The rules of chess, only as much as is needed to write moves as Kd1 or Nxe4+
// instead of c1d1. This has nothing to do with how Cagefish thinks.

import (
	"errors"
	"strconv"
	"strings"
)

type Board struct {
	sq    [64]byte // 0 = empty, otherwise one of PNBRQKpnbrqk; a1 = 0, h8 = 63
	white bool     // side to move
	cr    string
	ep    int
	num   int // move number
}

type Move struct {
	from, to int
	promo    byte // 0 or one of nbrq
}

func (m Move) uci() string {
	s := name(m.from) + name(m.to)
	if m.promo != 0 {
		s += string(m.promo)
	}
	return s
}

func name(s int) string { return string(rune('a'+s%8)) + string(rune('1'+s/8)) }

func isWhite(p byte) bool { return p >= 'A' && p <= 'Z' }

func lower(p byte) byte {
	if isWhite(p) {
		return p + 32
	}
	return p
}

func parseFEN(fen string) (*Board, error) {
	f := strings.Fields(fen)
	if len(f) == 0 {
		return nil, errors.New("the position is empty")
	}
	b := &Board{ep: -1, white: true, num: 1, cr: "-"}
	rows := strings.Split(f[0], "/")
	if len(rows) != 8 {
		return nil, errors.New("a FEN needs 8 rows with / between them")
	}
	kings := map[byte]int{}
	for r, row := range rows {
		c := 0
		for i := 0; i < len(row); i++ {
			p := row[i]
			switch {
			case p >= '1' && p <= '8':
				c += int(p - '0')
			case strings.IndexByte("PNBRQKpnbrqk", p) >= 0:
				if c > 7 {
					return nil, errors.New("row " + strconv.Itoa(8-r) + " of the FEN is too long")
				}
				if lower(p) == 'p' && (r == 0 || r == 7) {
					return nil, errors.New("there is a pawn on the first or last row")
				}
				b.sq[(7-r)*8+c] = p
				kings[p]++
				c++
			default:
				return nil, errors.New("the FEN has a letter that is no piece: " + string(rune(p)))
			}
		}
		if c != 8 {
			return nil, errors.New("row " + strconv.Itoa(8-r) + " of the FEN does not have 8 squares")
		}
	}
	if kings['K'] != 1 || kings['k'] != 1 {
		return nil, errors.New("each side needs exactly one king")
	}
	if len(f) > 1 {
		if f[1] != "w" && f[1] != "b" {
			return nil, errors.New("after the pieces there must be w or b (who moves)")
		}
		b.white = f[1] == "w"
	}
	if len(f) > 2 {
		// Keep only castling rights whose king and rook are at home
		b.cr = ""
		for _, c := range []struct {
			r      string
			k, rk  int
			kp, rp byte
		}{{"K", 4, 7, 'K', 'R'}, {"Q", 4, 0, 'K', 'R'}, {"k", 60, 63, 'k', 'r'}, {"q", 60, 56, 'k', 'r'}} {
			if strings.Contains(f[2], c.r) && b.sq[c.k] == c.kp && b.sq[c.rk] == c.rp {
				b.cr += c.r
			}
		}
		if b.cr == "" {
			b.cr = "-"
		}
	}
	if len(f) > 3 && len(f[3]) == 2 && f[3][0] >= 'a' && f[3][0] <= 'h' {
		s, pawn, behind := int(f[3][0]-'a')+40, byte('p'), -8
		if !b.white {
			s, pawn, behind = int(f[3][0]-'a')+16, 'P', 8
		}
		if name(s) == f[3] && b.sq[s] == 0 && b.sq[s+behind] == pawn {
			b.ep = s
		}
	}
	if len(f) > 5 {
		if n, err := strconv.Atoi(f[5]); err == nil && n > 0 {
			b.num = n
		}
	}
	if b.inCheck(!b.white) {
		return nil, errors.New("the side that is not to move is in check, so this position is not possible")
	}
	return b, nil
}

// fen gives a clean version for the engine
func (b *Board) fen(half string) string {
	s := ""
	for r := 7; r >= 0; r-- {
		e := 0
		for c := 0; c < 8; c++ {
			if p := b.sq[r*8+c]; p == 0 {
				e++
			} else {
				if e > 0 {
					s += strconv.Itoa(e)
				}
				s, e = s+string(p), 0
			}
		}
		if e > 0 {
			s += strconv.Itoa(e)
		}
		if r > 0 {
			s += "/"
		}
	}
	side, ep := " w ", "-"
	if !b.white {
		side = " b "
	}
	if b.ep >= 0 {
		ep = name(b.ep)
	}
	return s + side + b.cr + " " + ep + " " + half + " " + strconv.Itoa(b.num)
}

var (
	knight = [][2]int{{1, 2}, {2, 1}, {2, -1}, {1, -2}, {-1, -2}, {-2, -1}, {-2, 1}, {-1, 2}}
	diag   = [][2]int{{1, 1}, {1, -1}, {-1, -1}, {-1, 1}}
	line   = [][2]int{{1, 0}, {0, 1}, {-1, 0}, {0, -1}}
	all    = append(append([][2]int{}, diag...), line...)
)

func step(s int, d [2]int) int {
	c, r := s%8+d[0], s/8+d[1]
	if c < 0 || c > 7 || r < 0 || r > 7 {
		return -1
	}
	return r*8 + c
}

func ways(p byte) (dirs [][2]int, slides bool) {
	switch lower(p) {
	case 'n':
		return knight, false
	case 'k':
		return all, false
	case 'b':
		return diag, true
	case 'r':
		return line, true
	case 'q':
		return all, true
	}
	return nil, false
}

func (b *Board) attacked(s int, byWhite bool) bool {
	for from := 0; from < 64; from++ {
		p := b.sq[from]
		if p == 0 || isWhite(p) != byWhite {
			continue
		}
		if lower(p) == 'p' {
			up := 1
			if !byWhite {
				up = -1
			}
			if step(from, [2]int{1, up}) == s || step(from, [2]int{-1, up}) == s {
				return true
			}
			continue
		}
		dirs, slides := ways(p)
		for _, d := range dirs {
			for t := step(from, d); t >= 0; t = step(t, d) {
				if t == s {
					return true
				}
				if !slides || b.sq[t] != 0 {
					break
				}
			}
		}
	}
	return false
}

func (b *Board) inCheck(white bool) bool {
	k := byte('k')
	if white {
		k = 'K'
	}
	for s := 0; s < 64; s++ {
		if b.sq[s] == k {
			return b.attacked(s, !white)
		}
	}
	return false
}

func (b *Board) legal() []Move {
	var ms []Move
	add := func(from, to int) {
		if lower(b.sq[from]) == 'p' && (to/8 == 0 || to/8 == 7) {
			for _, p := range []byte("qrbn") {
				ms = append(ms, Move{from, to, p})
			}
			return
		}
		ms = append(ms, Move{from, to, 0})
	}
	for s := 0; s < 64; s++ {
		p := b.sq[s]
		if p == 0 || isWhite(p) != b.white {
			continue
		}
		if lower(p) == 'p' {
			up, start := 1, 1
			if !b.white {
				up, start = -1, 6
			}
			if t := step(s, [2]int{0, up}); t >= 0 && b.sq[t] == 0 {
				add(s, t)
				if s/8 == start && b.sq[t+8*up] == 0 {
					add(s, t+8*up)
				}
			}
			for _, side := range []int{-1, 1} {
				t := step(s, [2]int{side, up})
				if t >= 0 && (t == b.ep || b.sq[t] != 0 && isWhite(b.sq[t]) != b.white) {
					add(s, t)
				}
			}
			continue
		}
		dirs, slides := ways(p)
		for _, d := range dirs {
			for t := step(s, d); t >= 0; t = step(t, d) {
				if b.sq[t] == 0 || isWhite(b.sq[t]) != b.white {
					add(s, t)
				}
				if !slides || b.sq[t] != 0 {
					break
				}
			}
		}
	}
	home, short, long := 4, "K", "Q"
	if !b.white {
		home, short, long = 60, "k", "q"
	}
	if !b.inCheck(b.white) {
		if strings.Contains(b.cr, short) && b.sq[home+1] == 0 && b.sq[home+2] == 0 && !b.attacked(home+1, !b.white) {
			ms = append(ms, Move{home, home + 2, 0})
		}
		if strings.Contains(b.cr, long) && b.sq[home-1] == 0 && b.sq[home-2] == 0 && b.sq[home-3] == 0 && !b.attacked(home-1, !b.white) {
			ms = append(ms, Move{home, home - 2, 0})
		}
	}
	ok := ms[:0]
	for _, m := range ms {
		if !b.play(m).inCheck(b.white) {
			ok = append(ok, m)
		}
	}
	return ok
}

func (b *Board) play(m Move) *Board {
	n := *b
	p := n.sq[m.from]
	n.sq[m.from] = 0
	switch {
	case lower(p) == 'p' && m.to == b.ep:
		n.sq[m.from/8*8+m.to%8] = 0
	case lower(p) == 'k' && m.to-m.from == 2:
		n.sq[m.from+1], n.sq[m.from+3] = n.sq[m.from+3], 0
	case lower(p) == 'k' && m.from-m.to == 2:
		n.sq[m.from-1], n.sq[m.from-4] = n.sq[m.from-4], 0
	}
	if m.promo != 0 {
		p = m.promo
		if b.white {
			p -= 32
		}
	}
	n.sq[m.to] = p
	n.ep = -1
	if lower(p) == 'p' && (m.to-m.from == 16 || m.from-m.to == 16) {
		n.ep = (m.from + m.to) / 2
	}
	for _, c := range []struct {
		s int
		r string
	}{{4, "KQ"}, {7, "K"}, {0, "Q"}, {60, "kq"}, {63, "k"}, {56, "q"}} {
		if m.from == c.s || m.to == c.s {
			for _, r := range c.r {
				n.cr = strings.ReplaceAll(n.cr, string(r), "")
			}
		}
	}
	n.white = !b.white
	if n.white {
		n.num++
	}
	return &n
}

func (b *Board) find(uci string) (Move, bool) {
	for _, m := range b.legal() {
		if m.uci() == uci {
			return m, true
		}
	}
	return Move{}, false
}

func (b *Board) san(m Move) string {
	p, s := lower(b.sq[m.from]), ""
	takes := b.sq[m.to] != 0
	switch {
	case p == 'k' && m.to-m.from == 2:
		s = "O-O"
	case p == 'k' && m.from-m.to == 2:
		s = "O-O-O"
	case p == 'p':
		if m.from%8 != m.to%8 {
			s = name(m.from)[:1] + "x"
		}
		s += name(m.to)
		if m.promo != 0 {
			s += "=" + string(m.promo-32)
		}
	default:
		s = string(p - 32)
		other, file, rank := false, false, false
		for _, o := range b.legal() {
			if o.to == m.to && o.from != m.from && b.sq[o.from] == b.sq[m.from] {
				other = true
				file = file || o.from%8 == m.from%8
				rank = rank || o.from/8 == m.from/8
			}
		}
		if other && (!file || rank) {
			s += name(m.from)[:1]
		}
		if file {
			s += name(m.from)[1:]
		}
		if takes {
			s += "x"
		}
		s += name(m.to)
	}
	n := b.play(m)
	if n.inCheck(n.white) {
		if len(n.legal()) == 0 {
			return s + "#"
		}
		return s + "+"
	}
	return s
}

// words writes a line of engine moves with move numbers
func (b *Board) words(ucis []string, max int) string {
	var out []string
	for i, u := range ucis {
		m, ok := b.find(u)
		if !ok {
			break
		}
		if i == max {
			out = append(out, "...")
			break
		}
		if b.white {
			out = append(out, strconv.Itoa(b.num)+".")
		} else if i == 0 {
			out = append(out, strconv.Itoa(b.num)+"...")
		}
		out = append(out, b.san(m))
		b = b.play(m)
	}
	return strings.ReplaceAll(strings.Join(out, " "), ". ", ".")
}
