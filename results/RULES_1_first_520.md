# Rules: StudyBrain 6 against normal Stockfish 19, studies solved to the end

Written 2026-12-29 01:14 UTC, before the first run of either engine under these rules.

- **Players.** StudyBrain 6 unchanged (fingerprint 7a9b74243478638c...) and Stockfish 19 built from the untouched tag sf_19. Both: 4 threads, 256 MB, 12 million positions for each move. Memory is cleared before each study.
- **Studies.** The 729 hard and 600 easy studies of the version 5 test. Version 6 was finished before they were opened, and no setting was chosen on them. "Hard" means Stockfish gets the first move wrong with 1 million positions, so the hard group favours StudyBrain. The two groups are reported separately.
- **Taken out before the run:** 24 studies whose printed line is under 3 half-moves, or whose printed final position Stockfish (2 million positions) does not see as won (+1.5) or held (-1.5). This removes some unsound studies, not all.
- **Order.** Shuffled with a fixed seed, two hard then one easy. The engines take turns in going first. Fingerprint of the list: 2797591b7bfb0a17...
- **Opponent.** Plays the printed solution, side lines included. When there is no printed move, plain Stockfish 19 (4 threads, 3 million positions) takes over.
- **Solved, win study:** the whole main line is played, or mate, or the opponent sees itself 10 pawns down four moves in a row. **Solved, draw study:** the whole main line is played, or the game is drawn, or better.
- **Not solved:** 10 pawns down six moves in a row, or a win study that ends drawn or stays at 0.00 for eight of the engine's moves outside the main line. At 80 half-moves: a win needs +5, a draw needs -1.5 or better, by the opponent's score.
- **Main result:** hard group, studies that only one of the two solves, two-sided sign test at 5%.
- **Also reported:** the easy group, wins and draws, and an estimate for all 11,781 studies (hard ones 6.2%, easy ones 93.8%).
- **End.** The run stops at 07:40 UTC, wherever it is, not because of a result. Only studies that both engines finished count.
