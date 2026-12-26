#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/**
 * Pure, self-contained Snake game logic.
 *
 * Deliberately free of Arduino / Screen / heap dependencies so it can be unit-tested natively
 * (see test/test_snake) and reused by the Snake adapter below without pulling in the display stack.
 *
 * The board is GRID_W cells wide and rows() tall. The snake body lives in a ring buffer sized to
 * the largest board, plus an occupancy bitmap for O(1) collision and food-placement checks. No
 * dynamic allocation: total state is ~2 KB and statically sized.
 */
class SnakeGame
{
  public:
    // Playfield dimensions in cells. Sized so that at CELL_PX = 4 the board and its border exactly
    // fill a 128x64 (default) or 128x128 (tallest) OLED below the score bar (layout in Snake.cpp).
    static constexpr uint8_t GRID_W = 31;
    static constexpr uint8_t GRID_H = 11; // default, and the minimum
    static constexpr uint8_t MAX_GRID_H = 27;

    // Initial snake length at the start of a game.
    static constexpr uint8_t START_LEN = 3;

    enum Direction : uint8_t { DIR_UP, DIR_DOWN, DIR_LEFT, DIR_RIGHT };

    struct Cell {
        uint8_t x;
        uint8_t y;
    };

    /**
     * (Re)start a game. The snake spawns horizontally in the middle of the board heading right,
     * and the first food is placed. `seed` drives deterministic food placement (xorshift32).
     */
    void reset(uint32_t seed);

    /// Board height for the next reset(), clamped to GRID_H..MAX_GRID_H. Call only before reset().
    void setRows(int16_t rows);
    uint8_t rows() const { return gridRows; }

    /**
     * Queue a heading. Each step() commits one, so a quick U-turn (two presses inside one tick)
     * takes both turns. A 180 of the last queued heading replaces it when that is legal, so a
     * mispress can be corrected. Returns false if ignored: a reversal into the neck, or a full queue.
     */
    bool setDirection(Direction d);

    /**
     * Steer relative to the current heading: a quarter turn clockwise, or counter-clockwise.
     * Clockwise is what the player sees on screen (UP -> RIGHT -> DOWN -> LEFT), remembering that
     * y grows downward. Relative to the last queued heading, so two presses inside one tick make
     * a U-turn over two steps.
     */
    void turn(bool clockwise);

    /**
     * Advance the simulation by one tick. Returns true if the snake is still alive afterwards,
     * false if this move ended the game (wall hit, self-collision, or board filled == win).
     * Once dead, further step() calls are no-ops returning false.
     */
    bool step();

    bool isPlaying() const { return alive; }
    bool isWon() const { return won; }
    uint16_t length() const { return len; }
    uint32_t score() const { return points; }

    Cell head() const { return body[headIdx]; }
    Cell food() const { return foodCell; }
    Direction direction() const { return dir; }

    /// True if cell (x,y) is currently part of the snake body.
    bool occupied(uint8_t x, uint8_t y) const { return getOcc(cellIndex(x, y)); }

    /// Iterate the body from tail (i == 0) to head (i == length()-1); used by the renderer.
    Cell bodyAt(uint16_t i) const { return body[(tailIdx + i) % CAP]; }

    /**
     * Test/aid seam: force the next food to a specific cell so unit tests can drive
     * deterministic growth. Unused in production. Caller must pass an unoccupied cell.
     */
    void placeFoodAt(uint8_t x, uint8_t y) { foodCell = {x, y}; }

  private:
    // Ring capacity == largest board (len is tracked explicitly)
    static constexpr uint16_t CAP = static_cast<uint16_t>(GRID_W) * MAX_GRID_H;

    Cell body[CAP] = {0};
    uint16_t headIdx = 0; // ring index of the head (front) cell
    uint16_t tailIdx = 0; // ring index of the tail (oldest) cell
    uint16_t len = 0;     // number of live body cells

    uint8_t occ[(CAP + 7) / 8] = {0}; // occupancy bitmap, indexed by cellIndex()

    uint8_t gridRows = GRID_H;
    Cell foodCell = {0, 0};
    Direction dir = DIR_RIGHT;
    static constexpr uint8_t MAX_TURNS = 2;
    Direction turns[MAX_TURNS] = {DIR_RIGHT, DIR_RIGHT}; // queued headings, oldest first
    uint8_t turnCount = 0;
    uint32_t points = 0;
    uint32_t rng = 1; // xorshift32 state (never 0)
    bool alive = false;
    bool won = false;

    static uint16_t cellIndex(uint8_t x, uint8_t y) { return static_cast<uint16_t>(y) * GRID_W + x; }
    bool getOcc(uint16_t idx) const { return (occ[idx >> 3] >> (idx & 7)) & 1u; }
    void setOcc(uint16_t idx) { occ[idx >> 3] |= static_cast<uint8_t>(1u << (idx & 7)); }
    void clearOcc(uint16_t idx) { occ[idx >> 3] &= static_cast<uint8_t>(~(1u << (idx & 7))); }

    uint32_t nextRandom();
    bool placeFood(); // returns false if the board is full (no free cell -> win)
    static bool isReverse(Direction a, Direction b);
};

#include "configuration.h"

#if HAS_SCREEN && BASEUI_HAS_GAMES

#include "Game.h"
#include "HighScoreTable.h"

/**
 * Snake as a hosted Game. Wraps the pure SnakeGame logic above and supplies the attract art, the
 * playfield renderer, the direction input, the length-based speed curve, and its own high-score
 * table. The new-high-score mesh announcement is shared by all games and lives in GamesModule.
 */
class Snake : public Game
{
  public:
    Snake();

    const char *name() const override { return "Snake"; }

    void start(uint32_t seed) override;
    bool tick() override { return game.step(); }
    bool isPlaying() const override { return game.isPlaying(); }
    uint32_t score() const override { return game.score(); }
    int32_t tickIntervalMs() const override;

    void handleInput(const InputEvent *event) override;

    void drawAttract(OLEDDisplay *display, int16_t x, int16_t y) override;
    void drawPlaying(OLEDDisplay *display, int16_t x, int16_t y) override;

    HighScoreTableBase &scores() override { return scores_; }

  private:
    // On-disk high-score record; layout preserved from the original SnakeModule so snake.dat keeps
    // loading. Magic 'SNEK', file version 1.
    struct SnakeEntry {
        uint32_t score;
        uint32_t nodeNum;
        char shortName[5]; // three characters, NUL-terminated
        uint32_t epoch;    // getValidTime(), 0 if no RTC
    } __attribute__((packed));

    SnakeGame game;
    HighScoreTable<SnakeEntry> scores_{"/prefs/snake.dat", 0x534E454Bu, 1, "Snake"};
};

#endif // HAS_SCREEN && BASEUI_HAS_GAMES
