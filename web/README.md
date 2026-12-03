# TashtegoGTO — the strategy browser

A keyboard-driven front end for `POST /strategy`, styled like a terminal. Type a
line and watch all 1326 combinations respond.

The page has a header and three columns:

- **header**: the pot (as if the acting seat calls), the five board boxes, and the
  setup: players, chips, ante and straddle, each picked from boxes. The chosen value
  has a bright rim.
- **left: the ledger.** Every action so far, each with the share of the seat's range
  that took it at that node (not cumulative), its EV over that share, and the stack
  after it. Under the newest line come the acting seat's options, marked `>`
  because they are keyboard-only.
- **centre: the grid.** Every combination's action mix, filled to its reach.
- **right**: blank for now.

```
npm install
npm run dev        # http://localhost:5173
```

It needs the API on `127.0.0.1:8080`, which is either

```bash
cd .. && ./build/server --port 8080          # local, with the tables on this machine
ssh -N -i ~/.ssh/key -L 8080:127.0.0.1:8080 ubuntu@<VM_IP>   # or the VM, DEPLOY.md section 9
```

`API_PORT=8081 npm run dev` points the proxy at another port, so a local server can
run beside a tunnel that holds 8080. Vite proxies `/api` to that port, so the page is same-origin and needs neither CORS
nor a token. To point at a deployed server instead, copy `.env.example` to `.env`
and set `VITE_API_URL` and `VITE_API_TOKEN` — and note that a token in the bundle is
readable by anyone who can open the page. The matching `Access-Control-Allow-Origin`
lives in `../server/deploy/nginx.conf`, off until you name an origin in the
`$cors_origin` map.

## The keyboard

| Key | Acting | Entering a board |
| --- | --- | --- |
| `f` `c` `s` `b` `a` | fold, call, small, big, all in | — |
| `2`–`9` `t` `j` `q` `k` `a` | — | rank |
| `s` `h` `d` `c` | — | suit, completing the card |
| `Backspace` | step back one spot (nothing is deleted) | drop the rank, then a card, then cancel |
| `n` | new hand | — |
| `Esc` | release the grid's locked meta | same |

## Moving through a hand

Click any past line to return to that spot. The lines after it stay on screen,
dimmed, until they are overwritten. If you play the action that was stored next, you
just step forward. If you play a different one, everything after the spot is dropped.

When an action closes a street, it shows at once as an ordinary line, followed by
the street's rule and the rank/suit prompt. While you type a card, its board box
shows the rank as `K_` until the suit is in. The grid stays on the node until the
street's last card is entered.

Click a `flop`, `turn` or `river` rule to re-deal that street. Once its cards are in,
every later spot is asked for again on the new cards, and the cards of later streets
are kept. If a later card now collides with a new one, the replay stops there and
asks for that street again.

## Choosing a strategy

The header picks players (7, 5, 3), chips (400, 200, 100, 50, 25), ante (0, 1, 2, 4)
and straddle. The page uses any file the server lists at those players, chips and
ante, whatever its tag. It prefers the lowest memory stage, then the lowest metas
stage. When there is none, the centre says `untrained`. That is always the case with
straddle on (nothing trains a straddle yet) and with 25 chips (the server takes
multiples of 10). Changing the setup starts a new hand.

## Temperature

Fixed at an inverse temperature of ln(2^40) per pot. Every policy is a softmax over
each option's return as a share of the pot, so an option worth one pot more is
played 2^40 times as often.

## Reading the grid

Each of the 169 cells is one row of columns, one per combination — 6 for a pair, 4
suited, 12 offsuit. **A column's height is the combination's reach**: how much of
it is still in the acting seat's range, the product of that seat's own policy along
the line. Heights are scaled so the most-reached combination fills its column:
every column keeps its proportion to every other, but a thin river range is as
tall as a preflop one. An
empty column is a hand the line has ruled out. Inside that height the column fills
from the bottom in action order:

| | fold | call | raise | raise | all in |
| --- | --- | --- | --- | --- | --- |
| | blue | green | pink | red | purple |

**Columns are ordered by how close the hand is to a flush**, most first. For each
combination, count the board cards plus hole cards in each suit the hole cards
actually contribute to, and take the largest; ties go to the hand whose card in that
suit is higher. On a two-spade flop every A♠5x therefore sits left of every Ax5♠ —
both hold three spades, and the ace outranks the five. The order changes with the
board, which is the point: it is the board that decides what "suited" is worth.

**Eliminated combinations are black and keep their place in that order**: on
K♦3♦2♣, A♦3♦ is the leftmost A3s column and the one blacked out. Two separate
things eliminate a column, and the grid does not distinguish them:

- the combination uses a board card;
- the strategy has no record of that node.

Hovering a combination highlights its hand meta: every combination with the same
key stays bright and the rest dim. A click locks that highlight so the cursor can
move. Click it again, or press `Esc`, to release it.

Strategy files carry no visit counts, so there is no thin-cluster cut. EVs are in
chips relative to folding.

## Street changes

The server cannot replay past a street without its cards, so a street rollover is
announced as a rejected request. Sending an action that closes a street returns

```
400 {"code": "needsBoard", "street": "flop", "cards": 3, ...}
```

and the client reads that as "hold the action, ask for three cards". A 400 per
street in the network log is normal.

## Layout

```
src/
  api/     client.ts   the fetch layer; errors classified by their code
           types.ts    the response contract: game, key, spot
  hand/    useHand.ts  the state machine: frames, cursor, ending, board entry, replay
           model.ts    the setup choices, strategy resolution, the fixed temperature
           stats.ts    range share and EV of an option at a node
           keys.ts     the keymap
  grid/    layout.ts   169 cells -> 1326 strips, asserted complete at load
           order.ts    flush-closeness column order
           RangeGrid.tsx
  ui/      Header.tsx  pot, board, setup boxes
           Ledger.tsx  the hand, option rows, board entry
```
