# Rules: the last test, from 1,000 to 3,000 studies

Written 2026-12-31 00:45 UTC, before either engine played any of these 2,000 studies to the end.

- **Why.** nour asked for more studies, 3,000 in all. The first 1,000 results were known, so the 2,000 new studies are also reported alone.
- **Players.** Cagefish and Stockfish 19 (tag sf_19). Cagefish is run as the program of the first 1,000 studies, StudyBrain 6 (fingerprint 7a9b74243478638c...), which plays the same moves as Cagefish. Both: 4 threads, 256 MB, 12 million positions a move, memory cleared before each study.
- **Studies.** All that are left in the cloud and usable by the check of the first run (printed line of 3 half-moves or more, final position seen as won or held): 305 from the 1,329 of the first runs, all 144 hard ones of the 3,000 studies set aside on 2026-12-28, and 1,551 of its easy ones, shuffled with a fixed seed (../../ files not published; pre2.py, seed 20261231, fingerprint of the places 7bbe77e8a7b4b624). None was among the first 1,000.
- **The mix.** 184 hard (93 wins, 91 draws) and 1,816 easy (1,092 wins, 724 draws). No more hard ones are left. "Hard" means as before that Stockfish 19 gets the first move wrong with 1 thread and 1 million positions.
- **Seen before.** The 3,000 were used once, for a first-move test of StudyBrain 6 on 2026-12-28 (all hard ones, 150 easy ones). The engine was not changed after that.
- **Opponent and counting.** As in ../more_480/RULES.md. One difference: for the 1,695 studies from the 3,000 only the main line is stored, so the opponent has no printed side lines there and Stockfish 19 (3 million positions) takes over sooner. Both engines meet the same opponent.
- **Main result.** Hard studies among all 3,000 (851): studies that only one of the two solves, two-sided sign test at 5%.
- **Also reported.** The new 2,000 alone, hard and easy apart, wins and draws, and the estimate for all studies (hard 6.2%, easy 93.8%). The hard share here is not the natural one, so the plain total of all 3,000 is no estimate for studies in general.
- **End.** Exactly 3,000, whatever the result. After the first 1,000 new studies an interim table is shown; it changes nothing. After a machine stop the run goes on with the missing games; each game counts once.
- **Privacy.** Results by place number only, no positions and no moves in the project files.

## Change of plan, 2026-12-31 01:36 UTC

Written before any result of the new studies was counted or looked at.

- **What changes.** Only the hard studies of the list are still played, all 184. The remaining easy ones are not played.
- **Why.** nour's wish, not the results: the engine was made to find what Stockfish does not find, so the hard studies are what the comparison is about.
- **Easy studies already played** stay in the count. They were the next ones in the fixed shuffled order, not chosen by result. A study that only one engine had played is finished first.
- **Main result** stays the same: all 851 hard studies. The interim table falls away.
