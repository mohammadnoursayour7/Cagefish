# Rules: from 520 to 1,000 studies

Written 2026-12-29 23:32 UTC, before either engine played any of these 480 studies.

- **Why.** nour asked for more studies, up to 1,000. The first 520 results were already known when this was decided. So the 480 new studies are also reported alone, as a separate check.
- **Studies.** Numbers 521 to 1,000 of the shuffled list that was fixed before the first run (../pre.py, seed 20261229). No choice was made by looking at results. Untouched studies of the project are not used.
- **Players.** StudyBrain 6 (same file as before, fingerprint 7a9b74243478638c...) and Stockfish 19 (tag sf_19, bench 2497913). Both: 4 threads, 256 MB, 12 million positions a move, memory cleared before each study.
- **Opponent and counting.** As in ../RULES.md, with one change: a game is drawn by repetition only when a position is really on the board for the third time. This is the corrected rule that the results of the first 520 already use.
- **Main result.** Hard studies among all 1,000: studies that only one of the two solves, two-sided sign test at 5%.
- **Also reported.** The new 480 alone, hard and easy apart, wins and draws, and the estimate for all studies (hard 6.2%, easy 93.8%).
- **End.** Exactly 1,000 studies, whatever the result. If the machine stops, the run goes on with the missing games. Each game counts once.
