# worst-chess-bot

A deliberately bad-move UCI engine written in C++. It asks Stockfish to score
every legal move, then plays the move with the lowest evaluation from its own
side's perspective. Its Stockfish search budget is 200 ms per move in 1-minute
games, 1 second in 3-minute games, 2 seconds in 5-minute games, and 5 seconds
in 10-minute games. The game length is detected from the clock values in the
first UCI `go` command for each game. If no clock values are provided, it uses
the 200 ms default. Use the official
[`lichess-bot`](https://github.com/lichess-bot-devs/lichess-bot) client to
connect it to Lichess.

In unusually complex positions, Stockfish may not score every legal move
before the time limit and the engine picks the worst-scored move among those it
did score.

## Install and build

Download the Stockfish 19 Linux x86-64 universal release from the
[official release page](https://github.com/official-stockfish/Stockfish/releases/tag/sf_19),
verify its SHA-256 checksum, and install it:

```sh
curl -L --fail --show-error \
  https://github.com/official-stockfish/Stockfish/releases/download/sf_19/stockfish-linux-x86-64-universal.tar.gz \
  -o /tmp/stockfish-19.tar.gz
echo "9defc0d4e55d49c65a6d042f3e571a39fcea499ade6dbe741b53b8c65e03611f  /tmp/stockfish-19.tar.gz" \
  | sha256sum -c -
mkdir -p /tmp/stockfish-19
tar -xzf /tmp/stockfish-19.tar.gz -C /tmp/stockfish-19 \
  stockfish/stockfish-linux-x86-64-universal
sudo install -m 755 \
  /tmp/stockfish-19/stockfish/stockfish-linux-x86-64-universal \
  /usr/local/bin/stockfish
```

This asset is for Linux x86-64. Choose the matching asset on the official
release page for a different platform. Install a C++17 compiler separately if
you do not already have one.

Build the engine:

```sh
g++ -std=c++17 -O2 -Wall -Wextra -pedantic worst_engine.cpp -o worst_engine
```

By default, the engine looks for `stockfish` on `PATH`. Specify another
executable path with `--stockfish` or the `STOCKFISH_PATH` environment variable:

```sh
./worst_engine --stockfish /usr/local/bin/stockfish
# or
STOCKFISH_PATH=/usr/local/bin/stockfish ./worst_engine
```

The executable speaks UCI, so the Lichess client can launch it directly.

## Connect to Lichess

1. Follow the [`lichess-bot` installation instructions](https://github.com/lichess-bot-devs/lichess-bot)
   and prepare a Lichess BOT account with an OAuth token that has bot-play
   permission.
2. In the `lichess-bot` checkout, copy `config.yml.default` to `config.yml`.
   Set your token and engine configuration, replacing the example paths:

   ```yaml
   token: "YOUR_LICHESS_BOT_TOKEN"
   url: "https://lichess.org/"

   engine:
     dir: "/absolute/path/to/worst-chess-bot"
     name: "worst_engine"
     protocol: "uci"
     ponder: false
   ```

3. If Stockfish is not on the client's `PATH`, set its path when starting the
   client. Keep your token private and do not commit it:

   ```sh
   STOCKFISH_PATH=/usr/local/bin/stockfish python3 lichess-bot.py
   ```

   Otherwise, start the client from its checkout:

   ```sh
   python3 lichess-bot.py
   ```

The engine repository contains the C++ source; it does not contain Stockfish
or the Lichess client.
