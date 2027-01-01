package main

import (
	"bufio"
	"fmt"
	"os"
	"sort"
	"strings"
	"testing"
)

// lines of "fen|uci=san,uci=san" made by python-chess
func TestAgainstPythonChess(t *testing.T) {
	f, err := os.Open("/tmp/rbt/ref.txt")
	if err != nil {
		t.Skip()
	}
	sc := bufio.NewScanner(f)
	sc.Buffer(nil, 1<<20)
	n := 0
	for sc.Scan() {
		p := strings.Split(sc.Text(), "|")
		b, err := parseFEN(p[0])
		if err != nil {
			t.Fatal(p[0], err)
		}
		var got []string
		for _, m := range b.legal() {
			got = append(got, m.uci()+"="+b.san(m))
		}
		sort.Strings(got)
		if g := strings.Join(got, ","); g != p[1] {
			t.Fatalf("%s\n got %s\nwant %s", p[0], g, p[1])
		}
		n++
	}
	fmt.Println(n, "positions agree")
}

func feed(lines ...string) *answer {
	a := &answer{}
	for _, x := range lines {
		a.read(x)
	}
	return a
}

func TestVerdicts(t *testing.T) {
	info := func(s string) string {
		return "info depth 9 seldepth 9 multipv 1 score " + s + " nodes 5 nps 1 hashfull 0 tbhits 0 time 1 pv h6g6 h8g8"
	}
	save := func(j string) string {
		return "info string save found a draw, positions 9 judged " + j + " nodes 5 line h6g6 h8g8"
	}
	back := "info string save takes the draw back, nodes 5"
	wanted := "info string Cagefish: Stockfish wanted h5g5 with score -500"
	cage := "info string cage found 500 below 200 nodes 5 line h6g6 h8g8"
	best := "bestmove h6g6 ponder h8g8"
	for i, c := range []struct {
		a            *answer
		result, sure string
	}{
		{feed(info("mate 3"), best), "WIN for White, mate in 3", "PROVEN"},
		{feed(info("mate 3 upperbound"), best), "Looks like a WIN", "NOT PROVEN"},
		{feed(info("mate -2"), best), "LOSS for White, mated in 2", "PROVEN"},
		{feed(info("cp 0"), best), "Looks like a DRAW", "NOT PROVEN"},
		{feed(info("cp 350"), best), "Looks like a WIN", "NOT PROVEN"},
		{feed(info("cp -350"), best), "Looks like a LOSS", "NOT PROVEN"},
		{feed(info("cp 90"), best), "White is better", "NOT PROVEN"},
		{feed(info("cp -90"), best), "Black is better", "NOT PROVEN"},
		{feed(save("0"), info("cp -30"), wanted, best), "DRAW, White is saved", "PROVEN"},
		{feed(save("4"), info("cp -30"), wanted, best), "DRAW, White is saved", "NOT FULLY PROVEN"},
		{feed(save("0"), info("cp 0"), best), "DRAW, White is saved", "PROVEN"},
		{feed(save("4"), back, info("cp -400"), best), "Looks like a LOSS", "NOT PROVEN"},
		{feed(save("0"), info("cp -400"), "bestmove h5g5"), "Looks like a LOSS", "NOT PROVEN"},
		{feed(cage, info("cp 500"), wanted, best), "WIN for White", "NOT FULLY PROVEN"},
	} {
		r, s, _ := c.a.verdict(true)
		if !strings.HasPrefix(r, c.result) || !strings.HasPrefix(s, c.sure) {
			t.Errorf("%d: %q %q", i, r, s)
		}
	}
}
