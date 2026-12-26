// SnakeGame rings, direction changes, growth and collisions.
//
// Why: pure game logic with no other coverage; a step/collision regression is otherwise
// only visible on the device.
// Regression guarded: a reversal accepted, food on the body, or a collision not ending the
// game. The turn queue in setDirection()/step() is pinned because a single pending slot drops the
// second press of a quick U-turn, and the snake then runs straight on into a wall. setRows() is
// pinned because a board shorter than the screen leaves an invisible wall partway up the display.

#include "TestUtil.h"
#include "modules/games/Snake.h"
#include <unity.h>

// Pure-logic tests for SnakeGame: ring-buffer advance, reversal rejection, wall/self collision,
// growth on eat, and food-placement validity. No device globals or display stack required.

static const uint32_t kSeed = 0xC0FFEEu;

// Count how many board cells the snake currently occupies (cross-check for len()).
static uint16_t countOccupied(const SnakeGame &game)
{
    uint16_t n = 0;
    for (uint8_t y = 0; y < SnakeGame::GRID_H; y++)
        for (uint8_t x = 0; x < SnakeGame::GRID_W; x++)
            if (game.occupied(x, y))
                n++;
    return n;
}

static void test_reset_initialState()
{
    SnakeGame game;
    game.reset(kSeed);

    TEST_ASSERT_TRUE(game.isPlaying());
    TEST_ASSERT_FALSE(game.isWon());
    TEST_ASSERT_EQUAL_UINT16(SnakeGame::START_LEN, game.length());
    TEST_ASSERT_EQUAL_UINT32(0u, game.score());
    TEST_ASSERT_EQUAL_INT(SnakeGame::DIR_RIGHT, game.direction());

    // Head spawns at board centre; the whole test file relies on this anchor.
    SnakeGame::Cell head = game.head();
    TEST_ASSERT_EQUAL_UINT8(SnakeGame::GRID_W / 2, head.x);
    TEST_ASSERT_EQUAL_UINT8(SnakeGame::GRID_H / 2, head.y);

    // Exactly START_LEN cells occupied, and the head is one of them.
    TEST_ASSERT_EQUAL_UINT16(SnakeGame::START_LEN, countOccupied(game));
    TEST_ASSERT_TRUE(game.occupied(head.x, head.y));
}

static void test_food_isValidAndOffBody()
{
    SnakeGame game;
    game.reset(kSeed);
    SnakeGame::Cell food = game.food();
    TEST_ASSERT_TRUE(food.x < SnakeGame::GRID_W);
    TEST_ASSERT_TRUE(food.y < SnakeGame::GRID_H);
    TEST_ASSERT_FALSE(game.occupied(food.x, food.y)); // food never spawns on the snake
}

static void test_setDirection_rejectsReversal()
{
    SnakeGame game;
    game.reset(kSeed); // heading right

    TEST_ASSERT_FALSE(game.setDirection(SnakeGame::DIR_LEFT)); // 180 reversal -> rejected
    TEST_ASSERT_TRUE(game.setDirection(SnakeGame::DIR_UP));    // perpendicular -> ok
}

// UP then LEFT inside one tick is a U-turn: one turn per step, never a 180 in a single step.
static void test_setDirection_quickUTurnTakesBothTurns()
{
    SnakeGame game;
    game.reset(kSeed); // heading right, head (15,5)
    game.placeFoodAt(0, 0);

    TEST_ASSERT_TRUE(game.setDirection(SnakeGame::DIR_UP));
    TEST_ASSERT_TRUE(game.setDirection(SnakeGame::DIR_LEFT));

    TEST_ASSERT_TRUE(game.step());
    TEST_ASSERT_EQUAL_INT(SnakeGame::DIR_UP, game.direction());
    TEST_ASSERT_TRUE(game.step());
    TEST_ASSERT_EQUAL_INT(SnakeGame::DIR_LEFT, game.direction());
    TEST_ASSERT_EQUAL_UINT8(14, game.head().x);
    TEST_ASSERT_EQUAL_UINT8(4, game.head().y);

    // Queue drained: the heading holds.
    TEST_ASSERT_TRUE(game.step());
    TEST_ASSERT_EQUAL_INT(SnakeGame::DIR_LEFT, game.direction());
}

// Reversing a turn that hasn't been taken yet corrects it rather than being refused.
static void test_setDirection_oppositePressReplacesPendingTurn()
{
    SnakeGame game;
    game.reset(kSeed); // heading right
    game.placeFoodAt(0, 0);

    TEST_ASSERT_TRUE(game.setDirection(SnakeGame::DIR_UP));
    TEST_ASSERT_TRUE(game.setDirection(SnakeGame::DIR_DOWN));
    TEST_ASSERT_TRUE(game.step());
    TEST_ASSERT_EQUAL_INT(SnakeGame::DIR_DOWN, game.direction());
    TEST_ASSERT_TRUE(game.step());
    TEST_ASSERT_EQUAL_INT(SnakeGame::DIR_DOWN, game.direction());
}

// A held key repeats its direction; the repeats must not fill the queue and block the next turn.
static void test_setDirection_repeatsDoNotFillQueue()
{
    SnakeGame game;
    game.reset(kSeed);
    game.placeFoodAt(0, 0);

    for (int i = 0; i < 5; i++)
        TEST_ASSERT_TRUE(game.setDirection(SnakeGame::DIR_UP));
    TEST_ASSERT_TRUE(game.setDirection(SnakeGame::DIR_LEFT));
    TEST_ASSERT_FALSE(game.setDirection(SnakeGame::DIR_DOWN)); // third distinct turn: queue full

    TEST_ASSERT_TRUE(game.step());
    TEST_ASSERT_EQUAL_INT(SnakeGame::DIR_UP, game.direction());
    TEST_ASSERT_TRUE(game.step());
    TEST_ASSERT_EQUAL_INT(SnakeGame::DIR_LEFT, game.direction());
}

// Turns queued when a game ends must not steer the next one.
static void test_reset_clearsQueuedTurns()
{
    SnakeGame game;
    game.reset(kSeed);
    game.setDirection(SnakeGame::DIR_UP);
    game.setDirection(SnakeGame::DIR_LEFT);

    game.reset(kSeed);
    game.placeFoodAt(0, 0);
    TEST_ASSERT_TRUE(game.step());
    TEST_ASSERT_EQUAL_INT(SnakeGame::DIR_RIGHT, game.direction());
}

// turn() is the shoulder-button steering: a quarter turn relative to the current heading rather
// than an absolute direction. A quarter turn is never a reversal, so it always takes.
static void test_turn_cyclesThroughHeadings()
{
    SnakeGame game;
    game.reset(kSeed); // heading right
    game.placeFoodAt(0, 0);

    // Clockwise on screen (y grows downward): RIGHT -> DOWN -> LEFT -> UP -> RIGHT.
    const SnakeGame::Direction cw[] = {SnakeGame::DIR_DOWN, SnakeGame::DIR_LEFT, SnakeGame::DIR_UP, SnakeGame::DIR_RIGHT};
    for (SnakeGame::Direction want : cw) {
        game.turn(true);
        TEST_ASSERT_TRUE(game.step()); // commit the pending turn
        TEST_ASSERT_EQUAL_INT(want, game.direction());
    }

    // Counter-clockwise runs the cycle backwards: RIGHT -> UP -> LEFT -> DOWN -> RIGHT.
    const SnakeGame::Direction ccw[] = {SnakeGame::DIR_UP, SnakeGame::DIR_LEFT, SnakeGame::DIR_DOWN, SnakeGame::DIR_RIGHT};
    for (SnakeGame::Direction want : ccw) {
        game.turn(false);
        TEST_ASSERT_TRUE(game.step());
        TEST_ASSERT_EQUAL_INT(want, game.direction());
    }
}

// Two turns inside one tick must not chain into a 180 that runs the head into its own neck --
// they are taken one per step, which makes a U-turn.
static void test_turn_twiceInOneTickIsNotAReversal()
{
    SnakeGame game;
    game.reset(kSeed); // heading right
    game.placeFoodAt(0, 0);

    game.turn(true);
    game.turn(true); // RIGHT -> DOWN -> LEFT
    TEST_ASSERT_TRUE(game.step());
    TEST_ASSERT_EQUAL_INT(SnakeGame::DIR_DOWN, game.direction());
    TEST_ASSERT_TRUE(game.step());
    TEST_ASSERT_EQUAL_INT(SnakeGame::DIR_LEFT, game.direction());
    TEST_ASSERT_TRUE(game.isPlaying());
}

static void test_step_movesAndTailFollows()
{
    SnakeGame game;
    game.reset(kSeed);
    SnakeGame::Cell head = game.head();
    game.placeFoodAt(0, 0); // corner, off the snake -> guaranteed non-eating step

    TEST_ASSERT_TRUE(game.step());
    SnakeGame::Cell newHead = game.head();
    TEST_ASSERT_EQUAL_UINT8(head.x + 1, newHead.x); // moved one cell right
    TEST_ASSERT_EQUAL_UINT8(head.y, newHead.y);
    TEST_ASSERT_EQUAL_UINT16(SnakeGame::START_LEN, game.length()); // length unchanged when not eating
    TEST_ASSERT_EQUAL_UINT16(SnakeGame::START_LEN, countOccupied(game));
    TEST_ASSERT_EQUAL_UINT32(0u, game.score());
}

static void test_eat_growsAndScores()
{
    SnakeGame game;
    game.reset(kSeed);
    SnakeGame::Cell head = game.head();
    game.placeFoodAt(head.x + 1, head.y); // food directly ahead

    TEST_ASSERT_TRUE(game.step());
    TEST_ASSERT_EQUAL_UINT16(SnakeGame::START_LEN + 1, game.length()); // grew by one
    TEST_ASSERT_EQUAL_UINT32(1u, game.score());
    TEST_ASSERT_EQUAL_UINT16(SnakeGame::START_LEN + 1, countOccupied(game));

    // A fresh food was placed and is not on the snake.
    SnakeGame::Cell food = game.food();
    TEST_ASSERT_FALSE(game.occupied(food.x, food.y));
}

static void test_wallCollision_endsGame()
{
    SnakeGame game;
    game.reset(kSeed);
    game.placeFoodAt(0, 0);
    game.setDirection(SnakeGame::DIR_UP); // head is at mid-height; drive straight up into the wall

    bool alive = true;
    int guard = 0;
    while (alive && guard++ < SnakeGame::GRID_H + 4) {
        game.placeFoodAt(0, 0); // keep food out of the way each tick
        alive = game.step();
    }
    TEST_ASSERT_FALSE(alive);
    TEST_ASSERT_FALSE(game.isPlaying());
}

// On a 128x128 panel the board is MAX_GRID_H rows: the top wall is a full half-board from the spawn,
// and food can land in the added rows.
static void test_setRows_tallBoardIsFullyPlayable()
{
    SnakeGame game;
    game.setRows(SnakeGame::MAX_GRID_H);
    game.reset(kSeed);
    TEST_ASSERT_EQUAL_UINT8(SnakeGame::MAX_GRID_H, game.rows());
    TEST_ASSERT_EQUAL_UINT8(SnakeGame::MAX_GRID_H / 2, game.head().y);

    game.placeFoodAt(0, 0);
    game.setDirection(SnakeGame::DIR_UP);
    for (int i = 0; i < SnakeGame::MAX_GRID_H / 2; i++)
        TEST_ASSERT_TRUE(game.step());
    TEST_ASSERT_EQUAL_UINT8(0, game.head().y);
    TEST_ASSERT_FALSE(game.step()); // the wall is the top row, not GRID_H rows from the bottom

    bool foodBelowDefaultBoard = false;
    for (uint32_t seed = 1; seed <= 50; seed++) {
        game.reset(seed * kSeed);
        TEST_ASSERT_TRUE(game.food().y < SnakeGame::MAX_GRID_H);
        TEST_ASSERT_FALSE(game.occupied(game.food().x, game.food().y));
        foodBelowDefaultBoard |= game.food().y >= SnakeGame::GRID_H;
    }
    TEST_ASSERT_TRUE(foodBelowDefaultBoard);
}

// Out-of-range heights must clamp: more rows than MAX_GRID_H would overrun the body and bitmap.
static void test_setRows_clampsToSupportedRange()
{
    SnakeGame game;
    game.setRows(-4);
    TEST_ASSERT_EQUAL_UINT8(SnakeGame::GRID_H, game.rows());
    game.setRows(300);
    TEST_ASSERT_EQUAL_UINT8(SnakeGame::MAX_GRID_H, game.rows());
}

static void test_selfCollision_endsGame()
{
    SnakeGame game;
    game.reset(kSeed);
    TEST_ASSERT_EQUAL_UINT8(15, game.head().x); // anchor the deterministic path below
    TEST_ASSERT_EQUAL_UINT8(5, game.head().y);

    // Grow to length 5 along a straight horizontal line (cells (13..17, 5)).
    game.placeFoodAt(16, 5);
    TEST_ASSERT_TRUE(game.step());
    game.placeFoodAt(17, 5);
    TEST_ASSERT_TRUE(game.step());
    TEST_ASSERT_EQUAL_UINT16(5, game.length());

    // Curl back on itself: DOWN, LEFT, then UP re-enters an occupied body cell.
    game.setDirection(SnakeGame::DIR_DOWN);
    game.placeFoodAt(0, 0);
    TEST_ASSERT_TRUE(game.step());
    game.setDirection(SnakeGame::DIR_LEFT);
    game.placeFoodAt(0, 0);
    TEST_ASSERT_TRUE(game.step());
    game.setDirection(SnakeGame::DIR_UP);
    game.placeFoodAt(0, 0);
    TEST_ASSERT_FALSE(game.step()); // bites its own body
    TEST_ASSERT_FALSE(game.isPlaying());
}

static void test_deadGame_stepIsNoOp()
{
    SnakeGame game;
    game.reset(kSeed);
    game.setDirection(SnakeGame::DIR_UP);
    for (int i = 0; i < SnakeGame::GRID_H + 4; i++) {
        game.placeFoodAt(0, 0);
        game.step();
    }
    TEST_ASSERT_FALSE(game.isPlaying());
    uint32_t scoreBefore = game.score();
    TEST_ASSERT_FALSE(game.step()); // stays dead, no state change
    TEST_ASSERT_EQUAL_UINT32(scoreBefore, game.score());
}

void setUp(void) {}

void tearDown(void) {}

extern "C" {
void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_reset_initialState);
    RUN_TEST(test_food_isValidAndOffBody);
    RUN_TEST(test_setDirection_rejectsReversal);
    RUN_TEST(test_setDirection_quickUTurnTakesBothTurns);
    RUN_TEST(test_setDirection_oppositePressReplacesPendingTurn);
    RUN_TEST(test_setDirection_repeatsDoNotFillQueue);
    RUN_TEST(test_reset_clearsQueuedTurns);
    RUN_TEST(test_turn_cyclesThroughHeadings);
    RUN_TEST(test_turn_twiceInOneTickIsNotAReversal);
    RUN_TEST(test_step_movesAndTailFollows);
    RUN_TEST(test_eat_growsAndScores);
    RUN_TEST(test_wallCollision_endsGame);
    RUN_TEST(test_setRows_tallBoardIsFullyPlayable);
    RUN_TEST(test_setRows_clampsToSupportedRange);
    RUN_TEST(test_selfCollision_endsGame);
    RUN_TEST(test_deadGame_stepIsNoOp);
    exit(UNITY_END());
}

void loop() {}
}
