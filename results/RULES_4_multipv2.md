# Rules: Stockfish 19 with two lines (MultiPV 2) on the 851 hard studies

Written 2027-01-01 13:59 UTC, before this player played any of these studies to the end.

- **Why.** In a first-move test, Stockfish showing its two best lines did better than normal Stockfish. It was never played on complete studies. nour said yes to this test on 2027-01-01. The result is reported either way.
- **Player.** Stockfish 19 (tag sf_19, the same program file as in the earlier tests) with MultiPV 2. 4 threads, 256 MB, 12 million positions a move in total for both lines, memory cleared before each study. It plays the move of line 1, and the score of line 1 is used where a rule needs its own score.
- **Studies.** All 851 hard studies of ../last_2000/results_all.csv, the same for everyone.
- **Opponent and counting.** As in ../more_480/RULES.md and ../last_2000/RULES.md. The opponent is normal Stockfish 19 (one line, 3 million positions) after the printed solution.
- **Compared with** the saved results of Cagefish (753 solved) and normal Stockfish 19 (655 solved). Those are not played again.
- **Main result.** Cagefish against MultiPV 2: studies that only one of the two solves, two-sided sign test at 5%. Wins and draws are also reported apart, and MultiPV 2 against normal Stockfish.
- **Limits known before.** "Hard" means that normal Stockfish missed the first move with 1 thread and 1 million positions. That choice works against normal Stockfish most, and also against MultiPV 2, which is the same engine. One run each. Results of 4 threads change a little from run to run.
- **End.** All 851, whatever the result. After a machine stop the run goes on with the missing studies; each study counts once.
