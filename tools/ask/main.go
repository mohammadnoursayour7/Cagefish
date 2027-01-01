// AskCagefish: asks the unchanged Cagefish.exe about one position and says the answer in words.
// It only sends the position and the thinking time, and reads what the engine prints.
package main

import (
	"bufio"
	"fmt"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"strconv"
	"strings"
	"time"
)

const (
	threads = 4
	hashMB  = 1024
	usual   = 20.0 // seconds
)

// What the engine said
type answer struct {
	best      string
	score     int // hundredths of a pawn for the side to move
	mate      int // moves to mate, negative = we are mated, 0 = none
	bound     string
	pv        []string
	overruled string // Stockfish's own move, when a Cagefish search was believed instead
	itsScore  int
	cageGoal  int // 500 = win, 250 = big advantage, 0 = nothing found
	cageLine  []string
	save      bool // the draw search has a draw at the end
	judged    int  // end positions of that draw which only Stockfish's score calls a draw
	saveLine  []string
	seconds   float64
}

var (
	reInfo   = regexp.MustCompile(`^info depth .*?score (cp|mate) (-?\d+)( lowerbound| upperbound)?.*? pv (.+)$`)
	reCage   = regexp.MustCompile(`^info string cage found (-?\d+) below .* line (.+)$`)
	reSave   = regexp.MustCompile(`^info string save found a draw, positions \d+ judged (\d+) nodes \d+ line ?(.*)$`)
	reWanted = regexp.MustCompile(`^info string Cagefish: Stockfish wanted (\S+) with score (-?\d+)`)
)

func (a *answer) read(x string) {
	if m := reInfo.FindStringSubmatch(x); m != nil {
		n, _ := strconv.Atoi(m[2])
		a.score, a.mate = 0, 0
		if m[1] == "cp" {
			a.score = n
		} else {
			a.mate = n
		}
		a.bound, a.pv = strings.TrimSpace(m[3]), strings.Fields(m[4])
	} else if m := reCage.FindStringSubmatch(x); m != nil {
		a.cageGoal, _ = strconv.Atoi(m[1])
		a.cageLine = strings.Fields(m[2])
	} else if m := reSave.FindStringSubmatch(x); m != nil {
		a.save, a.saveLine = true, strings.Fields(m[2])
		a.judged, _ = strconv.Atoi(m[1])
	} else if strings.HasPrefix(x, "info string save takes the draw back") {
		a.save = false
	} else if m := reWanted.FindStringSubmatch(x); m != nil {
		a.overruled = m[1]
		a.itsScore, _ = strconv.Atoi(m[2])
	} else if strings.HasPrefix(x, "bestmove ") {
		a.best = strings.Fields(x)[1]
	}
}

func pawns(cp int) string {
	if cp == 0 {
		return "0.00"
	}
	return fmt.Sprintf("%+.2f", float64(cp)/100)
}

func starts(line []string, move string) bool { return len(line) > 0 && line[0] == move }

// verdict: the result in one line, how sure it is, and the line of moves behind it
func (a *answer) verdict(white bool) (result, sure string, line []string) {
	us, them := "White", "Black"
	if !white {
		us, them = them, us
	}
	line = a.pv
	if !starts(line, a.best) {
		line = []string{a.best}
	}
	// A mate score that is only a limit in the wrong direction proves nothing
	mated := a.mate < 0 && a.bound != "lowerbound"
	mates := a.mate > 0 && a.bound != "upperbound"
	cage := a.cageGoal > 0 && starts(a.cageLine, a.best)
	save := a.save && (starts(a.saveLine, a.best) || a.overruled != "" && a.cageGoal <= 0)
	switch {
	case mates && a.overruled == "":
		return fmt.Sprintf("WIN for %s, mate in %d", us, a.mate), "PROVEN. Stockfish found a forced mate.", line
	case cage && a.cageGoal >= 500:
		return "WIN for " + us, "NOT FULLY PROVEN, but strong. The cage search found a forced way to positions that Stockfish scores as winning.", a.cageLine
	case cage && a.overruled != "":
		return "BIG ADVANTAGE for " + us, "NOT PROVEN. The cage search found a forced way to positions that Stockfish scores as much better.", a.cageLine
	case save && (a.overruled != "" || a.mate == 0 && a.score < 30):
		if starts(a.saveLine, a.best) {
			line = a.saveLine
		}
		if a.judged == 0 {
			return "DRAW, " + us + " is saved", "PROVEN. The stalemate search found a draw against every reply.", line
		}
		return "DRAW, " + us + " is saved", fmt.Sprintf("NOT FULLY PROVEN, but strong. The stalemate search found a forced draw, but %d of its end positions are a draw only by Stockfish's score.", a.judged), line
	case mated:
		return fmt.Sprintf("LOSS for %s, mated in %d", us, -a.mate), "PROVEN. Stockfish found a forced mate for " + them + ".", line
	}
	sure = "NOT PROVEN. This is only Stockfish's score."
	s := a.score
	switch {
	case a.mate > 0:
		result = "Looks like a WIN for " + us
	case a.mate < 0:
		result = "Looks like a LOSS for " + us
	case s >= 200:
		result = "Looks like a WIN for " + us
	case s <= -200:
		result = "Looks like a LOSS for " + us
	case s > 30:
		result = us + " is better, but no clear win"
	case s < -30:
		result = them + " is better, but no clear win"
	default:
		result = "Looks like a DRAW"
	}
	return
}

func (a *answer) scoreText() string {
	if a.overruled != "" {
		// The engine puts a stand-in number in its last line here, so show Stockfish's real score
		if a.itsScore <= -20000 {
			return "Stockfish alone saw a loss by mate"
		}
		return pawns(a.itsScore) + " by Stockfish alone, which did not see this"
	}
	if a.mate != 0 {
		return "mate"
	}
	switch a.bound {
	case "lowerbound":
		return pawns(a.score) + " or higher"
	case "upperbound":
		return pawns(a.score) + " or lower"
	}
	return pawns(a.score)
}

func (a *answer) print(b *Board, w io.Writer) {
	san := func(u string) string {
		if m, ok := b.find(u); ok {
			return b.san(m)
		}
		return u
	}
	result, sure, line := a.verdict(b.white)
	fmt.Fprintf(w, "Best move:  %s\n", san(a.best))
	fmt.Fprintf(w, "Result:     %s\n", result)
	fmt.Fprintf(w, "How sure:   %s\n", sure)
	fmt.Fprintf(w, "Score:      %s\n", a.scoreText())
	if a.overruled != "" && a.overruled != a.best {
		fmt.Fprintf(w, "Stockfish:  wanted %s instead\n", san(a.overruled))
	}
	fmt.Fprintf(w, "Line:       %s\n", b.words(line, 16))
	fmt.Fprintf(w, "Time:       %.1f seconds\n", a.seconds)
}

func think(engine, fen string, seconds float64, b *Board, live bool) (*answer, error) {
	cmd := exec.Command(engine)
	in, err := cmd.StdinPipe()
	if err != nil {
		return nil, err
	}
	out, err := cmd.StdoutPipe()
	if err != nil {
		return nil, err
	}
	if err := cmd.Start(); err != nil {
		return nil, err
	}
	defer func() {
		io.WriteString(in, "quit\n")
		in.Close()
		t := time.AfterFunc(3*time.Second, func() { cmd.Process.Kill() })
		cmd.Wait()
		t.Stop()
	}()
	ms := int(seconds * 1000)
	fmt.Fprintf(in, "uci\nsetoption name Threads value %d\nsetoption name Hash value %d\nucinewgame\nisready\n", threads, hashMB)
	sc := bufio.NewScanner(out)
	sc.Buffer(make([]byte, 1<<16), 1<<22)
	a, start, shown := &answer{}, time.Now(), -1
	for sc.Scan() {
		x := strings.TrimSpace(sc.Text())
		if x == "readyok" {
			fmt.Fprintf(in, "position fen %s\ngo movetime %d\n", fen, ms)
			start = time.Now()
			continue
		}
		a.read(x)
		if a.best != "" {
			a.seconds = time.Since(start).Seconds()
			if live {
				fmt.Print("\r" + strings.Repeat(" ", 60) + "\r")
			}
			return a, nil
		}
		if s := int(time.Since(start).Seconds()); live && s != shown && len(a.pv) > 0 {
			shown = s
			if m, ok := b.find(a.pv[0]); ok {
				fmt.Printf("\r%-60s", fmt.Sprintf("Thinking, %d of %g seconds. Best so far: %s", s, seconds, b.san(m)))
			}
		}
	}
	return nil, fmt.Errorf("Cagefish.exe stopped without an answer")
}

func findEngine() string {
	var dirs []string
	if e, err := os.Executable(); err == nil {
		dirs = append(dirs, filepath.Dir(e))
	}
	if d, err := os.Getwd(); err == nil {
		dirs = append(dirs, d)
	}
	for _, d := range dirs {
		p := filepath.Join(d, "Cagefish.exe")
		if s, err := os.Stat(p); err == nil && !s.IsDir() {
			return p
		}
	}
	return ""
}

func solve(engine, text string, seconds float64) error {
	b, err := parseFEN(text)
	if err != nil {
		return err
	}
	half := "0"
	if f := strings.Fields(text); len(f) > 4 {
		if _, err := strconv.ParseUint(f[4], 10, 16); err == nil {
			half = f[4]
		}
	}
	if len(b.legal()) == 0 {
		if b.inCheck(b.white) {
			fmt.Println("This position is already checkmate.")
		} else {
			fmt.Println("This position is already stalemate, a draw.")
		}
		return nil
	}
	st, err := os.Stdout.Stat()
	live := err == nil && st.Mode()&os.ModeCharDevice != 0
	a, err := think(engine, b.fen(half), seconds, b, live)
	if err != nil {
		return err
	}
	a.print(b, os.Stdout)
	return nil
}

func parseSeconds(s string) (float64, error) {
	v, err := strconv.ParseFloat(strings.Replace(strings.TrimSpace(s), ",", ".", 1), 64)
	if err != nil || !(v >= 0.1 && v <= 86400) {
		return 0, fmt.Errorf("%q is not a number of seconds", s)
	}
	return v, nil
}

func main() {
	engine := findEngine()
	args := strings.Fields(strings.Join(os.Args[1:], " ")) // works with and without quotes
	fail := func(err error) {
		fmt.Println("Problem:", err)
		if len(args) == 0 {
			fmt.Print("Press Enter to close. ")
			bufio.NewReader(os.Stdin).ReadString('\n')
		}
		os.Exit(1)
	}
	if engine == "" {
		fail(fmt.Errorf("Cagefish.exe is not here. Put AskCagefish.exe in the same folder"))
	}
	if len(args) > 0 {
		// A FEN has up to 6 parts, the seconds come last. "sec" makes it clear with a short FEN
		seconds := usual
		last := args[len(args)-1]
		if n := len(args); n == 7 || n > 1 && n < 5 && last != "w" && last != "b" && last != "-" && !strings.ContainsAny(last, "KQkqabcdefgh") {
			v, err := parseSeconds(last)
			if err != nil {
				fail(err)
			}
			seconds, args = v, args[:n-1]
		} else if n > 7 {
			fail(fmt.Errorf("too many words. Type: AskCagefish.exe \"FEN\" seconds"))
		}
		if err := solve(engine, strings.Join(args, " "), seconds); err != nil {
			fail(err)
		}
		return
	}
	in := bufio.NewReader(os.Stdin)
	ask := func(q string) (string, bool) {
		fmt.Print(q)
		s, err := in.ReadString('\n')
		s = strings.Trim(strings.TrimSpace(s), `"'`)
		return s, err == nil || s != ""
	}
	fmt.Println("Cagefish. Paste a position (FEN) and press Enter. Press Enter alone to stop.")
	for {
		fen, ok := ask("\nFEN: ")
		if !ok || fen == "" {
			return
		}
		if _, err := parseFEN(fen); err != nil {
			fmt.Println("Problem:", err)
			continue
		}
		seconds := usual
		if s, _ := ask(fmt.Sprintf("Seconds to think (Enter = %g): ", usual)); s != "" {
			v, err := parseSeconds(s)
			if err != nil {
				fmt.Println("Problem:", err)
				continue
			}
			seconds = v
		}
		fmt.Println()
		if err := solve(engine, fen, seconds); err != nil {
			fmt.Println("Problem:", err)
		}
	}
}
