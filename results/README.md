# Results, study by study

`results_all.csv` has one line for each of the 1,244 studies.

| Column | Meaning |
| --- | --- |
| `place` | Place of the study in the Endgame Study Database VI (Harold van der Heijden) |
| `part` | `first 1000` or `new` (the last part) |
| `group` | `hard` or `easy` |
| `goal` | `win` or `draw` |
| `cf`, `sf` | 1 = solved by Cagefish, by Stockfish 19 |
| `cfline`, `sfline` | 1 = played the whole printed main line |

The positions and solutions belong to a licensed database, so they are not here.

`results_multipv2_851.csv` has the 851 hard studies again, with two more columns for Stockfish 19 searching two lines (MultiPV 2): `mpv` (1 = solved) and `mpvline` (1 = played the whole printed main line). [`RESULTS_multipv2.md`](RESULTS_multipv2.md) is the summary of that test.

The `RULES` files are copies of the rules as they were written before each part. The first three use the old name StudyBrain 6, which was the same engine. They and the summary mention scripts and folders that are not published here. "nour" is the author.

In the first part, some games were first ended one repetition too early. They were played on under the correct rule for both engines, and the file has the corrected results.
