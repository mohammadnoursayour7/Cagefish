# Results: Stockfish 19 with two lines (MultiPV 2) on the 851 hard studies

Finished 2027-01-01 22:42 UTC. Rules written before the first game: RULES.md. Counted with count_mpv.py. Per study: results_851.csv (place numbers only).

| Hard studies solved to the end | Cagefish | Stockfish 19, two lines | Stockfish 19, normal |
| --- | --- | --- | --- |
| All 851 | 753 (88.5%) | 693 (81.4%) | 655 (77.0%) |
| 540 wins | 489 (90.6%) | 436 (80.7%) | 421 (78.0%) |
| 311 draws | 264 (84.9%) | 257 (82.6%) | 234 (75.2%) |
| 667 from the first 1,000 | 595 | 550 | 525 |
| 184 new | 158 | 143 | 130 |

## Main result: Cagefish against two lines

- All: 71 solved only by Cagefish, 11 only by two lines. p = 7e-12. Difference 7.1 points (95% range 5.0 to 9.1).
- Wins: 57 against 4, p = 5e-13. Difference 9.8 points (7.1 to 12.5).
- Draws: 14 against 7, p = 0.19. Difference 2.3 points (-0.6 to 5.1). Not proven.

## Two lines against normal Stockfish

- All: 71 only with two lines, 33 only normal. p = 0.00025. Difference 4.5 points (2.1 to 6.8).
- Wins: 37 against 22, p = 0.067. Draws: 34 against 11, p = 0.0008.

## Other counts

- Of the 112 studies that Cagefish solved and normal Stockfish did not, two lines solved 64. In 48 studies only Cagefish succeeded.
- 21 studies were solved by at least one Stockfish setting but not by Cagefish. 77 by none of the three.
- Exact printed line: Cagefish 434, two lines 364, normal 327.
- No crashes, no study played twice.

## Limits

- "Hard" means that normal Stockfish missed the first move with 1 thread and 1 million positions. This favours Cagefish against both Stockfish settings, and normal Stockfish suffers most.
- One run per study. Results of 4 threads change a little from run to run.
- Cagefish and normal Stockfish are the saved results of the earlier tests, not new games.
- Two lines share the same 12 million positions a move. More thinking time was not tested.
