#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cctype>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <map>
#include <optional>
#include <poll.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

struct Move {
    int from = 0;
    int to = 0;
    char promotion = '\0';
};

struct Board {
    std::array<char, 64> squares{};
    bool whiteToMove = true;
    int castlingRights = 0;
    int enPassantSquare = -1;
};

constexpr int kWhiteKingSide = 1;
constexpr int kWhiteQueenSide = 2;
constexpr int kBlackKingSide = 4;
constexpr int kBlackQueenSide = 8;
constexpr int kDefaultMoveTimeMs = 200;
constexpr std::array<int, 4> kGameClockMs{60'000, 180'000, 300'000, 600'000};
constexpr std::array<int, 4> kMoveTimeMs{200, 1'000, 2'000, 5'000};
std::atomic<bool> gStopRequested{false};

std::optional<int> clockTimeFromGo(const std::string& command) {
    std::istringstream input(command);
    std::string token;
    int largestClock = -1;
    while (input >> token) {
        if (token != "wtime" && token != "btime") continue;
        int clockMs = -1;
        if (!(input >> clockMs)) break;
        if (clockMs >= 0) largestClock = std::max(largestClock, clockMs);
    }
    if (largestClock < 0) return std::nullopt;
    return largestClock;
}

int moveTimeForClock(int clockMs) {
    std::size_t closest = 0;
    long long closestDifference = std::llabs(
        static_cast<long long>(clockMs) - kGameClockMs[closest]);
    for (std::size_t index = 1; index < kGameClockMs.size(); ++index) {
        const long long difference = std::llabs(
            static_cast<long long>(clockMs) - kGameClockMs[index]);
        if (difference < closestDifference) {
            closest = index;
            closestDifference = difference;
        }
    }
    return kMoveTimeMs[closest];
}

bool isWhite(char piece) { return std::isupper(static_cast<unsigned char>(piece)); }
bool isBlack(char piece) { return std::islower(static_cast<unsigned char>(piece)); }
bool isOwnPiece(char piece, bool white) {
    return piece != '\0' && (white ? isWhite(piece) : isBlack(piece));
}
bool isEnemyPiece(char piece, bool white) {
    return piece != '\0' && (white ? isBlack(piece) : isWhite(piece));
}
int fileOf(int square) { return square % 8; }
int rankOf(int square) { return square / 8; }
int pieceType(char piece) {
    switch (static_cast<char>(std::tolower(static_cast<unsigned char>(piece)))) {
        case 'p': return 1;
        case 'n': return 2;
        case 'b': return 3;
        case 'r': return 4;
        case 'q': return 5;
        case 'k': return 6;
        default: return 0;
    }
}

Board startingPosition() {
    Board board;
    constexpr char backRank[] = "RNBQKBNR";
    for (int file = 0; file < 8; ++file) {
        board.squares[file] = backRank[file];
        board.squares[8 + file] = 'P';
        board.squares[48 + file] = 'p';
        board.squares[56 + file] =
            static_cast<char>(std::tolower(static_cast<unsigned char>(backRank[file])));
    }
    board.castlingRights = kWhiteKingSide | kWhiteQueenSide |
                           kBlackKingSide | kBlackQueenSide;
    return board;
}

Board parseFen(const std::string& fen) {
    std::istringstream input(fen);
    std::string placement, activeColor, castling, enPassant;
    if (!(input >> placement >> activeColor >> castling >> enPassant)) {
        throw std::invalid_argument("FEN must include placement, active color, castling, and en passant fields");
    }

    Board board;
    int rank = 7;
    int file = 0;
    for (char token : placement) {
        if (token == '/') {
            if (file != 8 || rank == 0) throw std::invalid_argument("invalid FEN board layout");
            --rank;
            file = 0;
        } else if (std::isdigit(static_cast<unsigned char>(token))) {
            file += token - '0';
            if (file > 8) throw std::invalid_argument("invalid FEN board layout");
        } else if (pieceType(token) != 0) {
            if (file >= 8 || rank < 0) throw std::invalid_argument("invalid FEN board layout");
            board.squares[rank * 8 + file++] = token;
        } else {
            throw std::invalid_argument("invalid piece in FEN");
        }
    }
    if (rank != 0 || file != 8) throw std::invalid_argument("incomplete FEN board layout");

    if (activeColor == "w") board.whiteToMove = true;
    else if (activeColor == "b") board.whiteToMove = false;
    else throw std::invalid_argument("invalid active color in FEN");

    if (castling != "-") {
        for (char right : castling) {
            switch (right) {
                case 'K': board.castlingRights |= kWhiteKingSide; break;
                case 'Q': board.castlingRights |= kWhiteQueenSide; break;
                case 'k': board.castlingRights |= kBlackKingSide; break;
                case 'q': board.castlingRights |= kBlackQueenSide; break;
                default: throw std::invalid_argument("invalid castling field in FEN");
            }
        }
    }
    if (enPassant != "-") {
        if (enPassant.size() != 2 || enPassant[0] < 'a' || enPassant[0] > 'h' ||
            enPassant[1] < '1' || enPassant[1] > '8') {
            throw std::invalid_argument("invalid en passant square in FEN");
        }
        board.enPassantSquare = (enPassant[1] - '1') * 8 + enPassant[0] - 'a';
    }
    return board;
}

bool isSquareAttacked(const Board& board, int square, bool byWhite) {
    const int file = fileOf(square);
    const int rank = rankOf(square);
    const int pawnSourceRank = rank + (byWhite ? -1 : 1);
    for (int df : {-1, 1}) {
        const int sourceFile = file + df;
        if (sourceFile >= 0 && sourceFile < 8 && pawnSourceRank >= 0 &&
            pawnSourceRank < 8) {
            const char piece = board.squares[pawnSourceRank * 8 + sourceFile];
            if (piece == (byWhite ? 'P' : 'p')) return true;
        }
    }

    constexpr int knightOffsets[][2] = {
        {-2, -1}, {-2, 1}, {-1, -2}, {-1, 2},
        {1, -2}, {1, 2}, {2, -1}, {2, 1}};
    for (const auto& offset : knightOffsets) {
        const int f = file + offset[0], r = rank + offset[1];
        if (f >= 0 && f < 8 && r >= 0 && r < 8 &&
            board.squares[r * 8 + f] == (byWhite ? 'N' : 'n')) return true;
    }

    for (int df = -1; df <= 1; ++df) {
        for (int dr = -1; dr <= 1; ++dr) {
            if (df == 0 && dr == 0) continue;
            const int f = file + df, r = rank + dr;
            if (f >= 0 && f < 8 && r >= 0 && r < 8 &&
                board.squares[r * 8 + f] == (byWhite ? 'K' : 'k')) return true;
        }
    }

    constexpr int directions[][2] = {
        {-1, -1}, {-1, 0}, {-1, 1}, {0, -1},
        {0, 1}, {1, -1}, {1, 0}, {1, 1}};
    for (int direction = 0; direction < 8; ++direction) {
        const int df = directions[direction][0], dr = directions[direction][1];
        int f = file + df, r = rank + dr;
        int distance = 1;
        while (f >= 0 && f < 8 && r >= 0 && r < 8) {
            const char piece = board.squares[r * 8 + f];
            if (piece != '\0') {
                if (isOwnPiece(piece, byWhite)) {
                    const int type = pieceType(piece);
                    const bool diagonal = df != 0 && dr != 0;
                    if (type == 5 || (distance == 1 && type == 6) ||
                        (diagonal && type == 3) || (!diagonal && type == 4)) return true;
                }
                break;
            }
            f += df;
            r += dr;
            ++distance;
        }
    }
    return false;
}

bool inCheck(const Board& board, bool whiteKing) {
    const char king = whiteKing ? 'K' : 'k';
    const auto found = std::find(board.squares.begin(), board.squares.end(), king);
    if (found == board.squares.end()) return true;
    return isSquareAttacked(board, static_cast<int>(found - board.squares.begin()), !whiteKing);
}

void addPawnMove(std::vector<Move>& moves, int from, int to, int promotionRank,
                 bool white) {
    if (rankOf(to) == promotionRank) {
        for (char kind : {'q', 'r', 'b', 'n'}) {
            moves.push_back({from, to, white
                ? static_cast<char>(std::toupper(static_cast<unsigned char>(kind)))
                : kind});
        }
    } else {
        moves.push_back({from, to});
    }
}

std::vector<Move> legalMoves(const Board& board) {
    std::vector<Move> moves;
    const bool white = board.whiteToMove;
    for (int from = 0; from < 64; ++from) {
        const char piece = board.squares[from];
        if (!isOwnPiece(piece, white)) continue;
        const int type = pieceType(piece);
        const int file = fileOf(from), rank = rankOf(from);

        if (type == 1) {
            const int direction = white ? 1 : -1;
            const int promotionRank = white ? 7 : 0;
            const int nextRank = rank + direction;
            if (nextRank >= 0 && nextRank < 8) {
                const int forward = nextRank * 8 + file;
                if (board.squares[forward] == '\0') {
                    addPawnMove(moves, from, forward, promotionRank, white);
                    const int startRank = white ? 1 : 6;
                    const int doubleRank = rank + 2 * direction;
                    const int doubleForward = doubleRank * 8 + file;
                    if (rank == startRank && board.squares[doubleForward] == '\0') {
                        moves.push_back({from, doubleForward});
                    }
                }
                for (int df : {-1, 1}) {
                    const int targetFile = file + df;
                    if (targetFile < 0 || targetFile >= 8) continue;
                    const int target = nextRank * 8 + targetFile;
                    if ((isEnemyPiece(board.squares[target], white) &&
                         pieceType(board.squares[target]) != 6) ||
                        target == board.enPassantSquare) {
                        addPawnMove(moves, from, target, promotionRank, white);
                    }
                }
            }
        } else if (type == 2) {
            constexpr int offsets[][2] = {
                {-2, -1}, {-2, 1}, {-1, -2}, {-1, 2},
                {1, -2}, {1, 2}, {2, -1}, {2, 1}};
            for (const auto& offset : offsets) {
                const int f = file + offset[0], r = rank + offset[1];
                if (f >= 0 && f < 8 && r >= 0 && r < 8 &&
                    !isOwnPiece(board.squares[r * 8 + f], white) &&
                    pieceType(board.squares[r * 8 + f]) != 6) {
                    moves.push_back({from, r * 8 + f});
                }
            }
        } else if (type == 3 || type == 4 || type == 5) {
            constexpr int directions[][2] = {
                {-1, -1}, {-1, 0}, {-1, 1}, {0, -1},
                {0, 1}, {1, -1}, {1, 0}, {1, 1}};
            for (int index = 0; index < 8; ++index) {
                const int df = directions[index][0], dr = directions[index][1];
                const bool diagonal = df != 0 && dr != 0;
                if ((type == 3 && !diagonal) || (type == 4 && diagonal)) continue;
                int f = file + df, r = rank + dr;
                while (f >= 0 && f < 8 && r >= 0 && r < 8) {
                    const int target = r * 8 + f;
                    if (isOwnPiece(board.squares[target], white)) break;
                    if (pieceType(board.squares[target]) != 6) {
                        moves.push_back({from, target});
                    }
                    if (board.squares[target] != '\0') break;
                    f += df;
                    r += dr;
                }
            }
        } else if (type == 6) {
            for (int df = -1; df <= 1; ++df) {
                for (int dr = -1; dr <= 1; ++dr) {
                    if (df == 0 && dr == 0) continue;
                    const int f = file + df, r = rank + dr;
                    if (f >= 0 && f < 8 && r >= 0 && r < 8 &&
                        !isOwnPiece(board.squares[r * 8 + f], white) &&
                        pieceType(board.squares[r * 8 + f]) != 6) {
                        moves.push_back({from, r * 8 + f});
                    }
                }
            }
            const int kingSquare = white ? 4 : 60;
            const int kingRight = white ? kWhiteKingSide : kBlackKingSide;
            const int queenRight = white ? kWhiteQueenSide : kBlackQueenSide;
            const char rook = white ? 'R' : 'r';
            const bool safeStart = from == kingSquare &&
                                   !isSquareAttacked(board, kingSquare, !white);
            if (safeStart && (board.castlingRights & kingRight) &&
                board.squares[kingSquare + 1] == '\0' &&
                board.squares[kingSquare + 2] == '\0' &&
                board.squares[kingSquare + 3] == rook &&
                !isSquareAttacked(board, kingSquare + 1, !white) &&
                !isSquareAttacked(board, kingSquare + 2, !white)) {
                moves.push_back({from, kingSquare + 2});
            }
            if (safeStart && (board.castlingRights & queenRight) &&
                board.squares[kingSquare - 1] == '\0' &&
                board.squares[kingSquare - 2] == '\0' &&
                board.squares[kingSquare - 3] == '\0' &&
                board.squares[kingSquare - 4] == rook &&
                !isSquareAttacked(board, kingSquare - 1, !white) &&
                !isSquareAttacked(board, kingSquare - 2, !white)) {
                moves.push_back({from, kingSquare - 2});
            }
        }
    }

    std::vector<Move> legal;
    for (const Move& move : moves) {
        Board next = board;
        const char movingPiece = next.squares[move.from];
        next.squares[move.to] = move.promotion == '\0' ? movingPiece : move.promotion;
        next.squares[move.from] = '\0';

        if (pieceType(movingPiece) == 1 && move.to == board.enPassantSquare &&
            fileOf(move.from) != fileOf(move.to)) {
            next.squares[move.to + (white ? -8 : 8)] = '\0';
        }
        if (pieceType(movingPiece) == 6 && std::abs(move.to - move.from) == 2) {
            const int rookFrom = move.to > move.from ? move.from + 3 : move.from - 4;
            const int rookTo = move.to > move.from ? move.from + 1 : move.from - 1;
            next.squares[rookTo] = next.squares[rookFrom];
            next.squares[rookFrom] = '\0';
        }

        if (pieceType(movingPiece) == 6) {
            next.castlingRights &= white ? ~(kWhiteKingSide | kWhiteQueenSide)
                                         : ~(kBlackKingSide | kBlackQueenSide);
        }
        if (move.from == 0 || move.to == 0) next.castlingRights &= ~kWhiteQueenSide;
        if (move.from == 7 || move.to == 7) next.castlingRights &= ~kWhiteKingSide;
        if (move.from == 56 || move.to == 56) next.castlingRights &= ~kBlackQueenSide;
        if (move.from == 63 || move.to == 63) next.castlingRights &= ~kBlackKingSide;

        next.enPassantSquare = -1;
        if (pieceType(movingPiece) == 1 && std::abs(move.to - move.from) == 16) {
            next.enPassantSquare = (move.from + move.to) / 2;
        }
        next.whiteToMove = !white;
        if (!inCheck(next, white)) legal.push_back(move);
    }
    return legal;
}

Board applyMove(const Board& board, const Move& move) {
    Board next = board;
    const char movingPiece = next.squares[move.from];
    next.squares[move.to] = move.promotion == '\0' ? movingPiece : move.promotion;
    next.squares[move.from] = '\0';
    if (pieceType(movingPiece) == 1 && move.to == board.enPassantSquare &&
        fileOf(move.from) != fileOf(move.to)) {
        next.squares[move.to + (board.whiteToMove ? -8 : 8)] = '\0';
    }
    if (pieceType(movingPiece) == 6 && std::abs(move.to - move.from) == 2) {
        const int rookFrom = move.to > move.from ? move.from + 3 : move.from - 4;
        const int rookTo = move.to > move.from ? move.from + 1 : move.from - 1;
        next.squares[rookTo] = next.squares[rookFrom];
        next.squares[rookFrom] = '\0';
    }
    if (pieceType(movingPiece) == 6) {
        next.castlingRights &= board.whiteToMove
            ? ~(kWhiteKingSide | kWhiteQueenSide)
            : ~(kBlackKingSide | kBlackQueenSide);
    }
    if (move.from == 0 || move.to == 0) next.castlingRights &= ~kWhiteQueenSide;
    if (move.from == 7 || move.to == 7) next.castlingRights &= ~kWhiteKingSide;
    if (move.from == 56 || move.to == 56) next.castlingRights &= ~kBlackQueenSide;
    if (move.from == 63 || move.to == 63) next.castlingRights &= ~kBlackKingSide;
    next.enPassantSquare = -1;
    if (pieceType(movingPiece) == 1 && std::abs(move.to - move.from) == 16) {
        next.enPassantSquare = (move.from + move.to) / 2;
    }
    next.whiteToMove = !board.whiteToMove;
    return next;
}

std::string squareName(int square) {
    return std::string{static_cast<char>('a' + fileOf(square)),
                       static_cast<char>('1' + rankOf(square))};
}

std::string moveName(const Move& move) {
    std::string result = squareName(move.from) + squareName(move.to);
    if (move.promotion != '\0') {
        result += static_cast<char>(std::tolower(static_cast<unsigned char>(move.promotion)));
    }
    return result;
}

bool parseMove(const Board& board, const std::string& text, Board& result) {
    for (const Move& move : legalMoves(board)) {
        if (moveName(move) == text) {
            result = applyMove(board, move);
            return true;
        }
    }
    return false;
}

Board setPosition(std::istringstream& input) {
    std::string kind;
    if (!(input >> kind)) throw std::invalid_argument("position requires startpos or fen");
    Board board;
    if (kind == "startpos") {
        board = startingPosition();
    } else if (kind == "fen") {
        std::string fen;
        for (int field = 0; field < 6; ++field) {
            std::string token;
            if (!(input >> token)) throw std::invalid_argument("incomplete FEN in position command");
            if (!fen.empty()) fen += ' ';
            fen += token;
        }
        board = parseFen(fen);
    } else {
        throw std::invalid_argument("position must start with startpos or fen");
    }

    std::string token;
    if (input >> token) {
        if (token != "moves") throw std::invalid_argument("expected moves after position");
        while (input >> token) {
            Board next;
            if (!parseMove(board, token, next)) {
                throw std::invalid_argument("illegal move: " + token);
            }
            board = next;
        }
    }
    return board;
}

class StockfishProcess {
public:
    explicit StockfishProcess(const std::string& executable) {
        int toChild[2];
        int fromChild[2];
        if (pipe(toChild) != 0) {
            throw std::runtime_error("could not create Stockfish pipes");
        }
        if (pipe(fromChild) != 0) {
            close(toChild[0]);
            close(toChild[1]);
            throw std::runtime_error("could not create Stockfish pipes");
        }

        pid_ = fork();
        if (pid_ < 0) {
            close(toChild[0]);
            close(toChild[1]);
            close(fromChild[0]);
            close(fromChild[1]);
            throw std::runtime_error("could not start Stockfish");
        }
        if (pid_ == 0) {
            dup2(toChild[0], STDIN_FILENO);
            dup2(fromChild[1], STDOUT_FILENO);
            close(toChild[0]);
            close(toChild[1]);
            close(fromChild[0]);
            close(fromChild[1]);
            execlp(executable.c_str(), executable.c_str(),
                   static_cast<char*>(nullptr));
            std::cerr << "Could not execute Stockfish: " << executable << '\n';
            _exit(127);
        }

        close(toChild[0]);
        close(fromChild[1]);
        inputFd_ = toChild[1];
        outputFd_ = fromChild[0];
        try {
            initialize();
        } catch (...) {
            shutdown();
            throw;
        }
    }

    ~StockfishProcess() { shutdown(); }

    StockfishProcess(const StockfishProcess&) = delete;
    StockfishProcess& operator=(const StockfishProcess&) = delete;

    const std::vector<std::string>& options() const { return options_; }

    void setOption(const std::string& command) { send(command); }

    void newGame() {
        send("ucinewgame");
        ready();
    }

    void ready() {
        send("isready");
        waitFor("readyok");
    }

    void analyze(const Board& board, const std::string& position, int moveTimeMs) {
        const std::vector<Move> legal = legalMoves(board);
        if (legal.empty()) {
            std::cout << "bestmove 0000\n" << std::flush;
            return;
        }

        send("setoption name MultiPV value " + std::to_string(legal.size()));
        send(position);
        send(makeSearchCommand(legal, moveTimeMs));

        using ScoresAtDepth = std::map<int, std::pair<int, std::string>>;
        std::map<int, ScoresAtDepth> scores;
        bool stopSent = false;

        while (true) {
            if (gStopRequested.load() && !stopSent) {
                send("stop");
                stopSent = true;
            }
            const std::optional<std::string> line = readLine(100);
            if (!line) continue;

            if (line->rfind("info ", 0) == 0) {
                recordScore(*line, scores);
            } else if (line->rfind("bestmove ", 0) == 0) {
                break;
            }
        }

        auto bestDepth = std::find_if(
            scores.rbegin(), scores.rend(),
            [&legal](const auto& entry) {
                if (entry.second.size() != legal.size()) return false;
                for (std::size_t index = 1; index <= legal.size(); ++index) {
                    if (entry.second.find(static_cast<int>(index)) == entry.second.end()) {
                        return false;
                    }
                }
                return true;
            });
        if (bestDepth == scores.rend()) {
            if (scores.empty()) {
                std::cout << "info string Stockfish returned no scores; "
                             "using first legal move\n"
                          << "bestmove " << moveName(legal.front()) << '\n'
                          << std::flush;
                return;
            }

            bestDepth = std::max_element(
                scores.rbegin(), scores.rend(),
                [](const auto& left, const auto& right) {
                    if (left.second.size() != right.second.size()) {
                        return left.second.size() < right.second.size();
                    }
                    return left.first < right.first;
                });
        }

        int worstScore = 0;
        std::string worstMove;
        bool firstScore = true;
        for (const auto& [multipv, scored] : bestDepth->second) {
            (void)multipv;
            if (firstScore || scored.first < worstScore) {
                worstScore = scored.first;
                worstMove = scored.second;
                firstScore = false;
            }
        }
        std::cout << "info string Stockfish depth " << bestDepth->first
                  << "; scored " << bestDepth->second.size() << '/'
                  << legal.size() << " moves; worst score " << worstScore << '\n'
                  << "bestmove " << worstMove << '\n' << std::flush;
    }

private:
    pid_t pid_ = -1;
    int inputFd_ = -1;
    int outputFd_ = -1;
    std::string bufferedOutput_;
    std::vector<std::string> options_;

    void initialize() {
        send("uci");
        while (true) {
            const std::optional<std::string> response = readLine();
            if (!response) continue;
            const std::string& line = *response;
            if (line.rfind("option ", 0) == 0 &&
                line.find("name MultiPV ") == std::string::npos) {
                options_.push_back(line);
            }
            if (line == "uciok") break;
        }
        ready();
    }

    void send(const std::string& command) {
        const std::string message = command + '\n';
        std::size_t written = 0;
        while (written < message.size()) {
            const ssize_t count = write(inputFd_, message.data() + written,
                                        message.size() - written);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) throw std::runtime_error("could not write to Stockfish");
            written += static_cast<std::size_t>(count);
        }
    }

    std::optional<std::string> readLine(int timeoutMs = -1) {
        while (true) {
            const std::size_t newline = bufferedOutput_.find('\n');
            if (newline != std::string::npos) {
                std::string line = bufferedOutput_.substr(0, newline);
                bufferedOutput_.erase(0, newline + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                return line;
            }

            pollfd descriptor{outputFd_, POLLIN, 0};
            const int ready = poll(&descriptor, 1, timeoutMs);
            if (ready < 0 && errno == EINTR) continue;
            if (ready < 0) throw std::runtime_error("error reading from Stockfish");
            if (ready == 0) return std::nullopt;

            char buffer[4096];
            const ssize_t count = read(outputFd_, buffer, sizeof(buffer));
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) throw std::runtime_error("Stockfish closed its output");
            bufferedOutput_.append(buffer, static_cast<std::size_t>(count));
        }
    }

    void waitFor(const std::string& expected) {
        while (readLine() != expected) {
        }
    }

    static std::string makeSearchCommand(const std::vector<Move>& legal,
                                         int moveTimeMs) {
        std::ostringstream command;
        command << "go movetime " << moveTimeMs << " searchmoves";
        for (const Move& move : legal) command << ' ' << moveName(move);
        return command.str();
    }

    static bool hasCompleteScore(
        const std::map<int, std::map<int, std::pair<int, std::string>>>& scores,
        std::size_t moveCount) {
        return std::any_of(scores.begin(), scores.end(),
                           [moveCount](const auto& entry) {
            if (entry.second.size() != moveCount) return false;
            for (std::size_t index = 1; index <= moveCount; ++index) {
                if (entry.second.find(static_cast<int>(index)) ==
                    entry.second.end()) {
                    return false;
                }
            }
            return true;
        });
    }

    static void recordScore(
        const std::string& line,
        std::map<int, std::map<int, std::pair<int, std::string>>>& scores) {
        std::istringstream input(line);
        std::string token;
        int depth = -1;
        int multipv = 1;
        int score = 0;
        std::string move;
        bool hasScore = false;
        while (input >> token) {
            if (token == "depth") {
                input >> depth;
            } else if (token == "multipv") {
                input >> multipv;
            } else if (token == "score") {
                std::string kind;
                int value = 0;
                if (!(input >> kind >> value)) return;
                if (kind == "mate") {
                    score = value > 0 ? 100000 - value : -100000 - value;
                } else if (kind == "cp") {
                    score = value;
                } else {
                    return;
                }
                hasScore = true;
            } else if (token == "pv") {
                input >> move;
                break;
            }
        }
        if (depth >= 0 && multipv > 0 && hasScore && !move.empty()) {
            scores[depth][multipv] = {score, move};
        }
    }

    void shutdown() noexcept {
        if (pid_ <= 0) return;
        if (inputFd_ >= 0) {
            const char quit[] = "quit\n";
            const ssize_t ignored = write(inputFd_, quit, sizeof(quit) - 1);
            (void)ignored;
            close(inputFd_);
            inputFd_ = -1;
        }
        if (outputFd_ >= 0) {
            close(outputFd_);
            outputFd_ = -1;
        }
        int status = 0;
        for (int attempt = 0; attempt < 50; ++attempt) {
            if (waitpid(pid_, &status, WNOHANG) == pid_) {
                pid_ = -1;
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        kill(pid_, SIGTERM);
        (void)waitpid(pid_, &status, 0);
        pid_ = -1;
    }
};

void runUci(StockfishProcess& stockfish) {
    Board board = startingPosition();
    std::string position = "position startpos";
    std::thread searchThread;
    std::string line;
    std::optional<int> selectedMoveTimeMs;

    const auto stopSearch = [&searchThread]() {
        if (searchThread.joinable()) {
            gStopRequested.store(true);
            searchThread.join();
            gStopRequested.store(false);
        }
    };

    while (std::getline(std::cin, line)) {
        std::istringstream input(line);
        std::string command;
        if (!(input >> command)) continue;

        if (command == "stop") {
            stopSearch();
        } else if (command == "quit") {
            stopSearch();
            return;
        } else if (command == "go") {
            stopSearch();
            gStopRequested.store(false);
            if (!selectedMoveTimeMs) {
                if (const std::optional<int> clockMs = clockTimeFromGo(line)) {
                    selectedMoveTimeMs = moveTimeForClock(*clockMs);
                }
            }
            const Board searchBoard = board;
            const std::string searchPosition = position;
            const int moveTimeMs =
                selectedMoveTimeMs.value_or(kDefaultMoveTimeMs);
            searchThread = std::thread(
                [&stockfish, searchBoard, searchPosition, moveTimeMs]() {
                    try {
                        stockfish.analyze(searchBoard, searchPosition,
                                          moveTimeMs);
                    } catch (const std::exception& error) {
                        std::cerr << "Stockfish search failed: " << error.what()
                                  << '\n';
                        std::cout << "info string Stockfish search failed: "
                                  << error.what() << '\n'
                                  << "bestmove 0000\n" << std::flush;
                    }
                });
        } else {
            stopSearch();
            if (command == "uci") {
                std::cout << "id name Worst Move Stockfish C++\n"
                          << "id author worst-chess-bot\n";
                for (const std::string& option : stockfish.options()) {
                    std::cout << option << '\n';
                }
                std::cout << "uciok\n" << std::flush;
            } else if (command == "isready") {
                stockfish.ready();
                std::cout << "readyok\n" << std::flush;
            } else if (command == "setoption") {
                stockfish.setOption(line);
            } else if (command == "ucinewgame") {
                board = startingPosition();
                position = "position startpos";
                selectedMoveTimeMs.reset();
                stockfish.newGame();
            } else if (command == "position") {
                try {
                    board = setPosition(input);
                    position = line;
                } catch (const std::exception& error) {
                    std::cout << "info string invalid position: " << error.what()
                              << '\n' << std::flush;
                }
            }
        }
    }
    stopSearch();
}

}  // namespace

int main(int argc, char* argv[]) {
    std::string stockfishPath = "stockfish";
    if (const char* configuredPath = std::getenv("STOCKFISH_PATH")) {
        stockfishPath = configuredPath;
    }
    for (int index = 1; index < argc; ++index) {
        const std::string argument = argv[index];
        if (argument == "--stockfish" && index + 1 < argc) {
            stockfishPath = argv[++index];
        } else if (argument.rfind("--stockfish=", 0) == 0 &&
                   argument.size() > std::string("--stockfish=").size()) {
            stockfishPath = argument.substr(std::string("--stockfish=").size());
        } else if (argument == "--help") {
            std::cout << "Usage: worst_engine [--stockfish PATH | --stockfish=PATH]\n"
                      << "Stockfish defaults to STOCKFISH_PATH or 'stockfish' in PATH.\n";
            return 0;
        } else {
            std::cerr << "Unknown or incomplete argument: " << argument << '\n';
            return 2;
        }
    }

    try {
        std::signal(SIGPIPE, SIG_IGN);
        StockfishProcess stockfish(stockfishPath);
        runUci(stockfish);
    } catch (const std::exception& error) {
        std::cerr << "Engine startup failed: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
