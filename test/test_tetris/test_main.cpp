// TetrisGame::setRows() and the well height it gives (src/modules/games/Tetris.h).
//
// Why: the well has to reach the bottom of the display it is drawn on, and its height is chosen at
// run time, so gravity, locking and the ghost piece must all agree on the same floor.
// Regression guarded: a fixed 16-row well on a taller display, where pieces lock in mid-air partway
// down the screen; and an unclamped height, which would index past the board array.

#include "TestUtil.h"
#include "modules/games/Tetris.h"
#include <unity.h>

static const uint32_t kSeed = 0xC0FFEEu;

static bool rowHasBlocks(const TetrisGame &game, uint8_t row)
{
    for (uint8_t c = 0; c < TetrisGame::BOARD_COLS; c++)
        if (game.board[row][c])
            return true;
    return false;
}

void test_defaultWell_piecesLandOnTheLastRow()
{
    TetrisGame game;
    game.reset(kSeed);
    TEST_ASSERT_EQUAL_UINT8(TetrisGame::BOARD_ROWS, game.rows());

    game.hardDrop();
    TEST_ASSERT_TRUE(rowHasBlocks(game, TetrisGame::BOARD_ROWS - 1));
    for (uint8_t r = TetrisGame::BOARD_ROWS; r < TetrisGame::MAX_BOARD_ROWS; r++)
        TEST_ASSERT_FALSE(rowHasBlocks(game, r));
}

void test_setRows_tallWellPiecesLandOnTheLastRow()
{
    TetrisGame game;
    game.setRows(TetrisGame::MAX_BOARD_ROWS);
    game.reset(kSeed);

    game.hardDrop();
    TEST_ASSERT_TRUE(rowHasBlocks(game, TetrisGame::MAX_BOARD_ROWS - 1));

    // Gravity reaches the same floor as a hard drop.
    game.reset(kSeed);
    for (int i = 0; i < TetrisGame::MAX_BOARD_ROWS; i++)
        game.step();
    TEST_ASSERT_TRUE(rowHasBlocks(game, TetrisGame::MAX_BOARD_ROWS - 1));
}

void test_setRows_clampsToSupportedRange()
{
    TetrisGame game;
    game.setRows(4);
    TEST_ASSERT_EQUAL_UINT8(TetrisGame::BOARD_ROWS, game.rows());
    game.setRows(300);
    TEST_ASSERT_EQUAL_UINT8(TetrisGame::MAX_BOARD_ROWS, game.rows());
}

void setUp(void) {}

void tearDown(void) {}

extern "C" {
void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_defaultWell_piecesLandOnTheLastRow);
    RUN_TEST(test_setRows_tallWellPiecesLandOnTheLastRow);
    RUN_TEST(test_setRows_clampsToSupportedRange);
    exit(UNITY_END());
}

void loop() {}
}
