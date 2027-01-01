# Cagefish

**A chess engine for endgame studies, based on Stockfish 19.**
By Mohammad Nour Sayour

Strong engines still miss the key move of some composed endgame studies, because the move looks bad at first. Cagefish is a modified Stockfish 19 that saves part of its computing for moves like that.

[**Download for Windows**](../../releases/latest) · [How it works](#how-it-works) · [Results](#results) · [Build it yourself](#build-it-yourself)

## An example

| White to move and win | After 18.Nxc3, mate |
| :---: | :---: |
| ![Start position](docs/example_start.svg) | ![Final position, Black is mated](docs/example_mate.svg) |

*M. Babic, Yugoslav championship 1996, number 18 of the public CCET test set*

`1n6/Pp1p1p1p/1P1P1P1P/4K3/2p5/p7/rpp1P3/qkb1R3 w - - 0 1`

White promotes five pawns, each time to a knight, while the black king stays caged in the corner:

1.axb8=N c3 2.Na6 bxa6 3.b7 a5 4.b8=N a4 5.Nc6 dxc6 6.d7 c5 7.d8=N c4 8.Ne6 fxe6 9.Kd6 e5 10.f7 e4 11.f8=N e3 12.Ng6 hxg6 13.h7 g5 14.h8=N g4 15.Ng6 g3 16.Nf4 g2 17.Nd5 g1=Q 18.Nxc3 mate

With 4 threads and 12 million positions per move, Cagefish mated on move 18 in 3 of 3 runs. Stockfish 19 took a queen on move 1 in 3 of 3 runs, with a score of 0.00, and made the same choice after 1.5 billion positions.

## How it works

With 4 threads, one thread is the normal Stockfish search. The others look beyond its favourite move:

1. **Rivals (2 threads).** They search every move except the current favourites, so the other moves get full attention.
2. **Cage search (1 thread).** It follows lines where the opponent has few replies, however bad the material looks, and asks: can we force a winning score? It is a proof-number search.
3. **Stalemate search (same thread as the cage search).** It runs only when the engine is losing. It looks for a forced draw by giving everything away.

Stockfish's evaluation network is unchanged. When a helper overrules the normal move, the engine prints `info string Cagefish: Stockfish wanted ...`.

## Results

Both engines played 1,244 studies to the end, with 4 threads and 12 million positions per move.

| Studies | Number | Cagefish | Stockfish 19 | Only Cagefish | Only Stockfish |
| --- | --- | --- | --- | --- | --- |
| **Hard** | 851 | **753 (88.5%)** | 655 (77.0%) | 112 | 14 |
| Easy | 393 | 388 (98.7%) | 386 (98.2%) | 4 | 2 |

Please read these numbers with care:

- "Hard" means that Stockfish 19 misses the first move in a short search (1 thread, 1 million positions). This favours Cagefish.
- On easy studies there was no clear difference.
- In this table Stockfish ran in its normal setting. When it searches its two best lines (MultiPV 2), it solved 693 of the 851 hard studies. Cagefish still solved more wins (489 against 436 of 540), but on draws the lead (264 against 257 of 311) could be chance.
- Each engine played each study once, and results change a little from run to run.
- **This is not a claim that Cagefish is stronger in normal games.** It is a tool for studies.

The rules, written before each part was played, and the result of every study are in [`results`](results).

## Use it

Cagefish is a UCI engine without its own board. Use it in a chess program such as Cute Chess, Arena or En Croissant.

1. Download the zip from the [latest release](../../releases/latest) and unpack it. It needs 64-bit Windows and a processor with AVX2.
2. Add `Cagefish.exe` as an engine in your chess program.
3. Set **Threads** to 4 and **Hash** to 1024. With 2 threads there are no rivals, and with 1 thread it plays like normal Stockfish.
4. **Keep the engine on 1 line** (`MultiPV` 1, the default). Chess programs may call this the number of lines or variations. With 2 or more lines, Cagefish will not play a move that only the cage search or the stalemate search has found.

To ask about one position in plain words, keep `AskCagefish.exe` in the same folder, double-click it and paste the position (FEN).

| Option | Default | Meaning |
| --- | --- | --- |
| `Cage` | 1 | Cage search, 0 = off |
| `Save` | 4 | Stalemate search, 0 = off |
| `Rival` | 2 | Number of rival threads, 0 = off |

The other added options are for tests and are best left alone.

## Build it yourself

You need `make` and a C++ compiler. The network file is downloaded during the build.

```
cd src
make -j build ARCH=x86-64-avx2
```

The program is then `src/stockfish`, and it reports itself as Cagefish. For Windows, add `COMP=mingw`. The small helper in [`tools/ask`](tools/ask) is written in Go:

```
cd tools/ask
GOOS=windows GOARCH=amd64 go build -trimpath -ldflags "-s -w" -o AskCagefish.exe .
```

## Credits and licence

- **Stockfish.** Cagefish is Stockfish 19 (tag `sf_19`) with changes made in December 2026. Nearly all of the chess strength comes from the [Stockfish developers](AUTHORS). This is not an official Stockfish version, so please don't send them bug reports about it.
- **Author.** Mohammad Nour Sayour set the goal, explained studies by hand, proposed the ideas behind the cage and stalemate searches, and directed the work.
- **Use of AI.** The code of the changes, the test scripts and the first draft of the texts were written with Claude, an AI assistant by Anthropic, at the author's direction.
- **Studies.** The test studies come from Harold van der Heijden's Endgame Study Database VI. Its positions are licensed and are not included here.
- **Network.** Stockfish's network was trained on data from the Leela Chess Zero project, available under the Open Database License.
- **Board pictures.** Made with [python-chess](https://github.com/niklasf/python-chess), pieces by Colin M.L. Burnett.

Cagefish is free software under the [GNU General Public License, version 3](Copying.txt). If you share it or a changed version, the source code must be available under the same licence.
