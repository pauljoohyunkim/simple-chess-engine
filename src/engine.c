#include <assert.h>
#include <string.h>
#include "eval/pst.h"
#include "dev.h"
#include "engine.h"
#include "helper.h"

#define MAX(x,y) ((x) > (y) ? (x) : (y))
#define MIN(x,y) ((x) > (y) ? (y) : (x))

typedef unsigned int uint;

static inline SCE_Return SCE_Search_MakeMove_Wrapper(SCE_Context* ctx, SCE_Engine* ptr_engine, SCE_ChessMove move);
static inline bool SCE_Engine_AddTransposition(SCE_Engine* ptr_engine, uint64_t zobrist_hash, int score, uint8_t depth, SCE_ChessMove move, uint8_t flag);
static inline int SCE_Engine_ScoreMove(const SCE_Engine* ptr_engine, const SCE_Chessboard * ptr_board, SCE_ChessMove move, int ply);
static inline SCE_Return SCE_Engine_OrderMove_MVVLVA(SCE_ChessMoveList* ptr_movelist, const SCE_Engine * ptr_engine, const SCE_Chessboard * ptr_board, int tt_hint_move, int ply);
static inline int SCE_Engine_QuiescenceNegamax(SCE_Engine* ptr_engine,
                                               SCE_Context* ctx,
                                               int alpha,
                                               int beta);
static inline int SCE_Engine_AlphaBetaNegamax(SCE_Engine * ptr_engine,
                                              SCE_Context* ctx,
                                              const SCE_Engine_SearchControl * ptr_ctrl,
                                              int depth,
                                              int alpha,
                                              int beta);

static inline SCE_Return SCE_Search_MakeMove_Wrapper(SCE_Context* ctx, SCE_Engine* ptr_engine, SCE_ChessMove move) {
    if (ctx == NULL || ptr_engine == NULL) return SCE_INVALID_PARAM;

    // 1. Take snapshot of eval states
    SCE_EvalState eval_state = ctx->eval_state;

    // 2. Use delta evaluation on the eval states
    ptr_engine->delta_eval_function(ctx, &eval_state, ptr_engine, move);

    // 3. Try MakeMove.
    SCE_Return ret = SCE_MakeMove(ctx, move);
    // 4. If it succeeds, MakeMove will write the eval state into the undo_states. We write the new evaluation to the eval_states on the board
    if (ret == SCE_SUCCESS) {
        ctx->eval_state = eval_state;
        return SCE_SUCCESS;
    } else {
        return SCE_INVALID_MOVE;
    }

    return SCE_SUCCESS;
}

SCE_Return SCE_Engine_init(SCE_Context* ctx, SCE_Engine* ptr_engine, SCE_Eval eval_func, SCE_DeltaEval delta_eval_func, unsigned int transposition_table_log2_size) {
    if (ctx == NULL || ptr_engine == NULL || eval_func == NULL || delta_eval_func == NULL || transposition_table_log2_size == 0) return SCE_INVALID_PARAM;

    const size_t n_entries = 1ULL << transposition_table_log2_size;

    ptr_engine->transposition_table.entries = (SCE_TranspositionTableEntry*) aligned_alloc(sizeof(SCE_TranspositionTableEntry), n_entries * sizeof(SCE_TranspositionTableEntry));
    memset(ptr_engine->transposition_table.entries, 0, n_entries * sizeof(SCE_TranspositionTableEntry));
    if (ptr_engine->transposition_table.entries == NULL) return SCE_INTERNAL_ERROR;
    ptr_engine->transposition_table.table_size = n_entries;
    memset(ptr_engine->pawn_hash_table, 0, sizeof(ptr_engine->pawn_hash_table));

    ptr_engine->stop_searching = false;
    ptr_engine->eval_function = eval_func;
    ptr_engine->delta_eval_function = delta_eval_func;
    for (uint i = 0U; i < sizeof(ptr_engine->killer_moves)/sizeof(ptr_engine->killer_moves[0]); i++) {
        ptr_engine->killer_moves[i][0] = EMPTY_MOVE;
        ptr_engine->killer_moves[i][1] = EMPTY_MOVE;
    }

    // Compute the initial evaluation
    ptr_engine->eval_function(ctx, ptr_engine);

    return SCE_SUCCESS;
}

SCE_Return SCE_Engine_release(SCE_Engine* ptr_engine) {
    if (ptr_engine == NULL) return SCE_INVALID_PARAM;

    free(ptr_engine->transposition_table.entries);
    memset(ptr_engine->pawn_hash_table, 0, sizeof(ptr_engine->pawn_hash_table));
    ptr_engine->transposition_table.entries = NULL;
    ptr_engine->transposition_table.table_size = 0;
    ptr_engine->eval_function = NULL;
    ptr_engine->delta_eval_function = NULL;

    return SCE_SUCCESS;
}

bool SCE_Engine_AddPawnHashData(SCE_Engine* ptr_engine, uint64_t pawn_zobrist_hash, int32_t mg_score, int32_t eg_score, uint64_t passed_pawns, uint64_t isolated_pawns, uint64_t backward_pawns, uint64_t hanging_pawns) {
    if (ptr_engine == NULL || pawn_zobrist_hash == 0U) return false;

    const uint64_t key = pawn_zobrist_hash & (sizeof(ptr_engine->pawn_hash_table)/sizeof(ptr_engine->pawn_hash_table[0]) - 1U);
    const uint64_t score_data = (((uint64_t)mg_score) SCE_PHT_SET_MG_SCORE) | (((uint64_t)eg_score & 0xFFFFFFFFULL) SCE_PHT_SET_EG_SCORE);
    ptr_engine->pawn_hash_table[key].score_data = score_data;
    ptr_engine->pawn_hash_table[key].passed_pawns = passed_pawns;
    ptr_engine->pawn_hash_table[key].isolated_pawns = isolated_pawns;
    ptr_engine->pawn_hash_table[key].backward_pawns = backward_pawns;
    ptr_engine->pawn_hash_table[key].hanging_pawns = hanging_pawns;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    ptr_engine->pawn_hash_table[key].pawn_zobrist_hash_chksum = pawn_zobrist_hash ^ score_data ^ passed_pawns ^ isolated_pawns ^ backward_pawns ^ hanging_pawns;

    return true;
}

bool SCE_Engine_GetPawnHashData(SCE_PawnHashTableEntry* entry, SCE_Engine* ptr_engine, uint64_t pawn_zobrist_hash) {
    if (entry == NULL || ptr_engine == NULL || pawn_zobrist_hash == 0U) return false;

    const uint64_t key = pawn_zobrist_hash & (sizeof(ptr_engine->pawn_hash_table)/sizeof(ptr_engine->pawn_hash_table[0]) - 1U);
    const uint64_t table_chksum = ptr_engine->pawn_hash_table[key].pawn_zobrist_hash_chksum;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    const uint64_t table_score_data = ptr_engine->pawn_hash_table[key].score_data;
    const uint64_t table_isolated_pawns = ptr_engine->pawn_hash_table[key].isolated_pawns;
    const uint64_t table_backward_pawns = ptr_engine->pawn_hash_table[key].backward_pawns;
    const uint64_t table_hanging_pawns = ptr_engine->pawn_hash_table[key].hanging_pawns;
    const uint64_t table_passed_pawns = ptr_engine->pawn_hash_table[key].passed_pawns;

    if ((table_chksum ^ table_score_data ^ table_passed_pawns ^ table_isolated_pawns ^ table_backward_pawns ^ table_hanging_pawns) == pawn_zobrist_hash) {
        entry->pawn_zobrist_hash_chksum = table_chksum;
        entry->score_data = table_score_data;
        entry->passed_pawns = table_passed_pawns;
        entry->isolated_pawns = table_isolated_pawns;
        entry->backward_pawns = table_backward_pawns;
        entry->hanging_pawns = table_hanging_pawns;
        return true;
    } else {
        return false;
    }
}

// Returns true if succeeded.
static inline bool SCE_Engine_AddTransposition(SCE_Engine* ptr_engine, uint64_t zobrist_hash, int score, uint8_t depth, SCE_ChessMove move, uint8_t flag) {
    if (ptr_engine == NULL || zobrist_hash == 0U) return false;

    // Hash the zobrist hash for hash map.
    // Modulo by table size (which is exponent of 2).
    const uint64_t key = zobrist_hash & (ptr_engine->transposition_table.table_size - 1U);
    const uint64_t table_data = ptr_engine->transposition_table.entries[key].data;
    const uint64_t table_chksum = ptr_engine->transposition_table.entries[key].zobrist_hash_chksum;
    
    // Check if entry exists at the spot.
    if ((table_data ^ table_chksum) != zobrist_hash || depth >= (SCE_TT_GET_DEPTH(table_data))) {
        // Unassigned! Safe to add.
        const uint64_t data = (((uint64_t)(uint32_t)score) SCE_TT_SET_SCORE) |
                              (((uint64_t)depth) SCE_TT_SET_DEPTH) |
                              (((uint64_t)move) SCE_TT_SET_MOVE) |
                              (((uint64_t)flag) SCE_TT_SET_FLAG);
        ptr_engine->transposition_table.entries[key].data = data;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        ptr_engine->transposition_table.entries[key].zobrist_hash_chksum = zobrist_hash ^ data;
       // __atomic_store_n(&ptr_engine->transposition_table.entries[key].zobrist_hash_chksum,
       //                  zobrist_hash ^ data, __ATOMIC_RELEASE);
    } else {
        return false;
    }

    return true;
}

bool SCE_Engine_GetTranspositionData(uint64_t* data, const SCE_Engine* ptr_engine, uint64_t zobrist_hash) {
    if (data == NULL || ptr_engine == NULL || zobrist_hash == 0U) return false;

    const uint64_t key = zobrist_hash & (ptr_engine->transposition_table.table_size - 1U);
    const uint64_t table_chksum = ptr_engine->transposition_table.entries[key].zobrist_hash_chksum;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    const uint64_t table_data = ptr_engine->transposition_table.entries[key].data;

    if ((table_data ^ table_chksum) == zobrist_hash) {
        *data = table_data;
        return true;
    } else {
        return false;
    }
}

#define MVV_LVA_TT_HINT_MOVE INT_MAX
#define MVV_LVA_CAPTURE      1000000
#define MVV_LVA_PROMOTION     500000
#define KILLER_MOVE_1_VALUE   400000
#define KILLER_MOVE_2_VALUE   300000
#define PAWN_VALUE 100
#define KNIGHT_VALUE 320
#define BISHOP_VALUE 330
#define ROOK_VALUE 500
#define QUEEN_VALUE 900
#define KING_VALUE 1000
#define FLIP(x) ((x)^56)
static inline int SCE_Engine_ScoreMove(const SCE_Engine* ptr_engine, const SCE_Chessboard * ptr_board, SCE_ChessMove move, int ply) {
    assert(ptr_engine != NULL);
    assert(ptr_board != NULL);
    
    int score = 0;
    
    const uint flag = move SCE_CHESSMOVE_GET_FLAG;
    const uint moving_piece_idx = move SCE_CHESSMOVE_GET_SRC;
    PieceType moving_piece_type = UNASSIGNED_PIECE_TYPE;
    PieceType captured_piece_type = UNASSIGNED_PIECE_TYPE;
    const int piece_values[] = {
        PAWN_VALUE, KNIGHT_VALUE, BISHOP_VALUE, ROOK_VALUE, QUEEN_VALUE, KING_VALUE,
        PAWN_VALUE, KNIGHT_VALUE, BISHOP_VALUE, ROOK_VALUE, QUEEN_VALUE, KING_VALUE
    };

    // TODO: Extreme rare case of quiet promotion being a killer move, which would not get score of PROMOTION, which is higher than killer moves.

    moving_piece_type = ptr_board->mailbox[moving_piece_idx];
    assert(!IS_UNASSIGNED(moving_piece_type));

    if ((move SCE_CHESSMOVE_GET_FLAG) & SCE_CHESSMOVE_FLAG_CAPTURE) {
        // This is a capture.
        score += MVV_LVA_CAPTURE;

        // Determine victim
        // Captured piece depends on the flag
        if (flag == SCE_CHESSMOVE_FLAG_EN_PASSANT_CAPTURE) {
            const uint captured_piece_idx = ptr_board->to_move == WHITE ? (ptr_board->en_passant_idx - CHESSBOARD_DIMENSION) : (ptr_board->en_passant_idx + CHESSBOARD_DIMENSION);
            captured_piece_type = ptr_board->mailbox[captured_piece_idx];
        } else {
            const uint dst_idx = move SCE_CHESSMOVE_GET_DST;
            captured_piece_type = ptr_board->mailbox[dst_idx];
        }

        assert(!IS_UNASSIGNED(captured_piece_type));
        //if (moving_piece_type == UNASSIGNED || captured_piece_type == UNASSIGNED) return 0;

        // MVV-LVA scoring
        const int attacker_value = piece_values[moving_piece_type];
        const int victim_value = piece_values[captured_piece_type];
        
        score += (victim_value * 100) - attacker_value + (flag & SCE_CHESSMOVE_FLAG_FILTER_PROMOTION ? MVV_LVA_PROMOTION : 0);
        return score;
    } else if (ply != UNASSIGNED && ply < SCE_MAX_PLY && move == ptr_engine->killer_moves[ply][0]) {
        return KILLER_MOVE_1_VALUE;
    } else if (ply != UNASSIGNED && ply < SCE_MAX_PLY && move == ptr_engine->killer_moves[ply][1]) {
        return KILLER_MOVE_2_VALUE;
    } else {
        // Determine captured piece type
        const uint dst_idx = move SCE_CHESSMOVE_GET_DST;
        const uint src_idx_adjusted = ptr_board->to_move == WHITE ? moving_piece_idx : FLIP(moving_piece_idx);
        const uint dst_idx_adjusted = ptr_board->to_move == WHITE ? dst_idx : FLIP(dst_idx);
        int score = (flag & SCE_CHESSMOVE_FLAG_FILTER_PROMOTION) ? MVV_LVA_PROMOTION : 0;
        switch (moving_piece_type) {
            case W_PAWN:
            case B_PAWN:
                return score + PST[PST_PAWN][dst_idx_adjusted] - PST[PST_PAWN][src_idx_adjusted];
            case W_KNIGHT:
            case B_KNIGHT:
                return score + PST[PST_KNIGHT][dst_idx_adjusted] - PST[PST_KNIGHT][src_idx_adjusted];
            case W_BISHOP:
            case B_BISHOP:
                return score + PST[PST_BISHOP][dst_idx_adjusted] - PST[PST_BISHOP][src_idx_adjusted];
            case W_ROOK:
            case B_ROOK:
                return score + PST[PST_ROOK][dst_idx_adjusted] - PST[PST_ROOK][src_idx_adjusted];
            case W_QUEEN:
            case B_QUEEN:
                return score + PST[PST_QUEEN][dst_idx_adjusted] - PST[PST_QUEEN][src_idx_adjusted];
            case W_KING:
            case B_KING:
                {
                    const int mg_pst = PST[PST_KING_MIDDLE][dst_idx_adjusted] - PST[PST_KING_MIDDLE][src_idx_adjusted];
                    const int eg_pst = PST[PST_KING_END][dst_idx_adjusted] - PST[PST_KING_END][src_idx_adjusted];
                    const int phase = SCE_Eval_ComputePhase(ptr_board);
                    return score + ((mg_pst * phase) + (eg_pst * (TOTAL_PHASE_WEIGHT - phase))) / TOTAL_PHASE_WEIGHT;
                }
            default:
                return 0;
        }

        return 0;
    }
}

static inline SCE_Return SCE_Engine_OrderMove_MVVLVA(SCE_ChessMoveList* ptr_movelist, const SCE_Engine * ptr_engine, const SCE_Chessboard * ptr_board, int tt_hint_move, int ply) {
    if (ptr_movelist == NULL) return SCE_INVALID_BOARD_STATE;

    // Keeps track of how many elements are sorted.
    uint n_sorted = 0U;
    int move_scores[N_MAX_MOVES] = { 0 };

    if (tt_hint_move != EMPTY_MOVE) {
        // Check if exists, and try first.
        for (uint i = n_sorted; i < ptr_movelist->count; i++) {
            if (ptr_movelist->moves[i] == tt_hint_move) {
                // Swap with the first entry.
                const SCE_ChessMove temp = ptr_movelist->moves[n_sorted];
                ptr_movelist->moves[n_sorted] = tt_hint_move;
                ptr_movelist->moves[i] = temp;
                move_scores[n_sorted] = INT_MAX;
                n_sorted++;
                break;
            }
        }
    }

    // Compute MVV-LVA score.
    // TODO: Readjust scoring values
    // TODO: Maybe put killer move check inside scoring function, or refactor this.
    for (uint i = n_sorted; i < ptr_movelist->count; i++) {
        const SCE_ChessMove move = ptr_movelist->moves[i];
        move_scores[i] = SCE_Engine_ScoreMove(ptr_engine, ptr_board, move, ply);
    }

    // Sort based on score, remembering to update the score array too.
    while (n_sorted < ptr_movelist->count) {
        int argmax = n_sorted;
        for (uint i = n_sorted; i < ptr_movelist->count; i++) {
            if (move_scores[argmax] < move_scores[i]) {
                argmax = i;
            }
        }
        // Swap move
        {
            const SCE_ChessMove temp = ptr_movelist->moves[n_sorted];
            ptr_movelist->moves[n_sorted] = ptr_movelist->moves[argmax];
            ptr_movelist->moves[argmax] = temp;
        }
        // Swap score
        {
            const int temp = move_scores[n_sorted];
            move_scores[n_sorted] = move_scores[argmax];
            move_scores[argmax] = temp;
        }

        n_sorted++;
    }


    return SCE_SUCCESS;
}

bool SCE_DetectRepetition(const SCE_Context * ctx) {
    if (ctx == NULL) return false;

    const SCE_Chessboard * ptr_board = &ctx->board;
    if (ptr_board->history.count < 2) return false;

    for (int i = ptr_board->history.count - 2; i >= (int)ptr_board->history.count - (int)ptr_board->half_move_clock; i -= 2) {
        if (ptr_board->undo_states[i].zobrist_hash == ptr_board->zobrist_hash) {
            return true;
        }
    }

    return false;
}

#define SQUARE_COLOR(sq_idx) (((sq_idx) ^ ((sq_idx) >> 3)) & 1)
bool SCE_DetectInsufficientMaterial(const SCE_Context * ctx) {
    if (ctx == NULL) return false;

    // Pawn existence check
    if (ctx->board.bitboards[W_PAWN] || ctx->board.bitboards[B_PAWN]) return false;

    // Rook/Queen existence check
    if (ctx->board.bitboards[W_ROOK] || ctx->board.bitboards[B_ROOK] || ctx->board.bitboards[W_QUEEN] || ctx->board.bitboards[B_QUEEN]) return false;

    // Specific cases
    {
        const uint64_t occupancy_w = SCE_Chessboard_Occupancy_Color(ctx, WHITE);
        const uint64_t occupancy_b = SCE_Chessboard_Occupancy_Color(ctx, BLACK);
        const unsigned int n_white = COUNT_SET_BITS(occupancy_w);
        const unsigned int n_black = COUNT_SET_BITS(occupancy_b);
        if (n_white <= 2 && n_black <= 2) {
            if ((n_white == 1 && n_black == 1)                      // King vs King
            || (ctx->board.bitboards[W_KNIGHT] && n_black == 1)     // King + Knight vs King
            || (n_white == 1 && ctx->board.bitboards[B_KNIGHT])     // King vs King + Knight
            || (ctx->board.bitboards[W_BISHOP] && n_black == 1)     // King + Bishop vs King
            || (n_white == 1 && ctx->board.bitboards[B_BISHOP])     // King vs King + Bishop
            ) {
                return true;
            }
            
            // King + Bishop vs King + Bishop where Bishops are of same color square.
            if (ctx->board.bitboards[W_BISHOP] && ctx->board.bitboards[B_BISHOP]) {
                const uint w_bishop_sq_idx = COUNT_TRAILING_ZEROS(ctx->board.bitboards[W_BISHOP]);
                const uint b_bishop_sq_idx = COUNT_TRAILING_ZEROS(ctx->board.bitboards[B_BISHOP]);

                if (SQUARE_COLOR(w_bishop_sq_idx) == SQUARE_COLOR(b_bishop_sq_idx)) return true;
            }
        }
    }

    return false;
}

#define DUMMY_VALUE_FROM_STOPPING_SEARCH 0
static inline int SCE_Engine_QuiescenceNegamax(SCE_Engine* ptr_engine,
                                               SCE_Context* ctx,
                                               int alpha,
                                               int beta) {
    #ifdef NODE_COUNT
    ctx->node_count++;
    #endif
    if (ptr_engine->stop_searching) return DUMMY_VALUE_FROM_STOPPING_SEARCH;
    const int phase = ctx->eval_state.phase;
    const int mg_score = ctx->eval_state.mg_score;
    const int eg_score = ctx->eval_state.eg_score;
    const int static_eval = (ctx->board.to_move == WHITE ? 1 : -1) * (mg_score * phase + eg_score * (TOTAL_PHASE_WEIGHT - phase)) / TOTAL_PHASE_WEIGHT;

    int best_value = static_eval;
    if (best_value >= beta) return best_value;
    if (best_value > alpha) alpha = best_value;

    // Move generation
    SCE_ChessMoveList moves;
    SCE_Return ret = SCE_ChessMoveList_clear(&moves);
    assert(ret == SCE_SUCCESS);
    ret = SCE_GeneratePseudoLegalMoves(&moves, ctx, true);
    assert(ret == SCE_SUCCESS);

    // Order moves
    ret = SCE_Engine_OrderMove_MVVLVA(&moves, ptr_engine, &ctx->board, UNASSIGNED, UNASSIGNED);
    assert(ret == SCE_SUCCESS);

    for (uint i = 0U; i < moves.count; i++) {
        const SCE_ChessMove move = moves.moves[i];
        const uint flag = move SCE_CHESSMOVE_GET_FLAG;
        // Only get moves that are capture.
        //print_move_to_AN(move);
        assert((flag & SCE_CHESSMOVE_FLAG_CAPTURE) || (flag & SCE_CHESSMOVE_FLAG_FILTER_PROMOTION));

        //ret = SCE_MakeMove(ctx, move);
        ret = SCE_Search_MakeMove_Wrapper(ctx, ptr_engine, move);
        if (ret != SCE_SUCCESS) {
            continue;
        }

        int score = -SCE_Engine_QuiescenceNegamax(ptr_engine, ctx, -beta, -alpha);

        ret = SCE_UnmakeMove(ctx);
        assert(ret == SCE_SUCCESS);

        // Check for forced stop
        if (ptr_engine->stop_searching) {
            return DUMMY_VALUE_FROM_STOPPING_SEARCH;
        }

        if (score >= beta) return score;
        if (score > best_value) best_value = score;
        if (score > alpha) alpha = score;
    }

    return best_value;
}

// Minimum number of non-pawn, non-king pieces the side to move needs for NMP.
#define SCE_NMP_MIN_NONPAWN_PIECES (2)
#define HALF_MOVE_CUTOFF (100)
#define SCE_EVAL_DRAW (0)
#define SCE_EVAL_CHECKMATE (-100000)
#define SCE_MATE_THRESHOLD (90000)
static inline int SCE_Engine_AlphaBetaNegamax(SCE_Engine * ptr_engine,
                                              SCE_Context* ctx,
                                              const SCE_Engine_SearchControl * ptr_ctrl,
                                              int depth,
                                              int alpha,
                                              int beta) {
    #ifdef NODE_COUNT
    ctx->node_count++;
    #endif
    if (ptr_engine->stop_searching) return DUMMY_VALUE_FROM_STOPPING_SEARCH;
    if (ctx->board.half_move_clock >= HALF_MOVE_CUTOFF) return SCE_EVAL_DRAW;
    if (SCE_DetectRepetition(ctx)) return SCE_EVAL_DRAW;
    if (SCE_DetectInsufficientMaterial(ctx)) return SCE_EVAL_DRAW;

    if (depth <= 0) {
        //return ptr_engine->eval_function(ptr_board);
        return SCE_Engine_QuiescenceNegamax(ptr_engine, ctx, alpha, beta);
    }

    const int ply = ctx->current_search_depth - depth;
    SCE_ChessMove tt_hint_move = EMPTY_MOVE;
    // Zobrist-Transposition-Table Lookup
    uint64_t transposition_data;
    const bool transposition_data_exists = SCE_Engine_GetTranspositionData(&transposition_data, ptr_engine, ctx->board.zobrist_hash);
    if (transposition_data_exists) {
        tt_hint_move = SCE_TT_GET_MOVE(transposition_data);
        const uint tt_depth = SCE_TT_GET_DEPTH(transposition_data);
        if (depth <= (int) tt_depth) {
            // Useful result.
            int tt_entry_score = SCE_TT_GET_SCORE(transposition_data);
            if (tt_entry_score > SCE_MATE_THRESHOLD) {
                tt_entry_score -= ply;
            } else if (tt_entry_score < -SCE_MATE_THRESHOLD) {
                tt_entry_score += ply;
            }

            int tt_flag = SCE_TT_GET_FLAG(transposition_data);
            switch (tt_flag) {
                case SCE_TF_EXACT:
                    return tt_entry_score;
                case SCE_TF_ALPHA:
                    if (tt_entry_score <= alpha) return alpha;
                    break;
                case SCE_TF_BETA:
                    if (tt_entry_score >= beta) return beta;
                    break;
                default:
                    break;
            }
        }
    }

    const int alpha_original = alpha;

    // Move generation
    SCE_ChessMove best_move = EMPTY_MOVE;

    const uint64_t king_sq = ctx->board.bitboards[ctx->board.to_move == WHITE ? W_KING : B_KING];
    const bool is_in_check = SCE_IsSquareAttacked(ctx, king_sq, ctx->board.to_move == WHITE ? BLACK : WHITE);

    SCE_Return ret;

    // NMP
    if (ptr_ctrl->use_nmp && depth > ptr_ctrl->nmp_reduction && ptr_ctrl->nmp_reduction > 0 && ply > 0 && !is_in_check) {
        // Zugzwang guards:
        //  1. No two null moves in a row.
        //  2. Side to move needs enough non-pawn material (K+P and K+minor endings are zugzwang-prone).
        //  3. Static eval must already be >= beta (null move is only worthwhile when we are "winning").
        const uint64_t to_move_occupancy = ctx->board.to_move == WHITE ? ctx->board.occupancy_w : ctx->board.occupancy_b;
        const uint64_t to_move_king = ctx->board.bitboards[ctx->board.to_move == WHITE ? W_KING : B_KING];
        const uint64_t to_move_pawn = ctx->board.bitboards[ctx->board.to_move == WHITE ? W_PAWN : B_PAWN];
        const uint64_t to_move_nonpawn = to_move_occupancy ^ to_move_king ^ to_move_pawn;

        const bool prev_was_null = ctx->board.history.count > 0U && ctx->board.history.moves[ctx->board.history.count - 1U] == EMPTY_MOVE;
        const bool enough_material = COUNT_SET_BITS(to_move_nonpawn) >= SCE_NMP_MIN_NONPAWN_PIECES;
        const int nmp_phase = ctx->eval_state.phase;
        const int nmp_static_eval = (ctx->board.to_move == WHITE ? 1 : -1) * (ctx->eval_state.mg_score * nmp_phase + ctx->eval_state.eg_score * (TOTAL_PHASE_WEIGHT - nmp_phase)) / TOTAL_PHASE_WEIGHT;

        if (!prev_was_null && enough_material && nmp_static_eval >= beta) {
            ret = SCE_Search_MakeMove_Wrapper(ctx, ptr_engine, EMPTY_MOVE);
            assert(ret == SCE_SUCCESS);

            const int nmp_score = -SCE_Engine_AlphaBetaNegamax(ptr_engine, ctx, ptr_ctrl, depth-1-(ptr_ctrl->nmp_reduction), -beta, -beta + 1);

            ret = SCE_UnmakeMove(ctx);
            assert(ret == SCE_SUCCESS);

            // Cutoff
            if (nmp_score >= beta) {
                int capped_score = (nmp_score > SCE_MATE_THRESHOLD) ? beta : nmp_score;
                SCE_Engine_AddTransposition(ptr_engine, ctx->board.zobrist_hash, capped_score, depth, EMPTY_MOVE, SCE_TF_BETA);
                return capped_score;
            }
        }
    }

    SCE_ChessMoveList moves;

    ret = SCE_ChessMoveList_clear(&moves);
    assert(ret == SCE_SUCCESS);
    ret = SCE_GeneratePseudoLegalMoves(&moves, ctx, false);
    assert(ret == SCE_SUCCESS);
    if (moves.count == 0) {
        // Number of pseudolegal moves already tells us that we need to check for mate.
        if (is_in_check) {
            return SCE_EVAL_CHECKMATE + ply;
        } else {
            return SCE_EVAL_DRAW;
        }
    }
    // MVV-LVA Guessing and sorting
    ret = SCE_Engine_OrderMove_MVVLVA(&moves, ptr_engine, &ctx->board, tt_hint_move, ply);
    assert(ret == SCE_SUCCESS);

    // Iterating through moves
    /**
     * Note: To help my understanding of alpha-beta, here is an explanation.
     * Alpha: score that I can guarantee I can get.
     * Beta: Score that opponent can guarantee they can get.
     * 
     * Example:
     * 1. Suppose I search for a move, and it evaluates to +5 after searching (This is done recursively, which will be outlined from Step 2). My alpha is +5.
     * 2. I explore second move,
     * 2.1. Exploring this move, the opponent has a move that evaluates to +2. The beta is +2 now.
     * 3. This means if I choose this move, opponent has a move that evaluates to +2. I might as well take the first move.
     */
    unsigned int legal_move_count = 0U;
    for (uint i = 0U; i < moves.count; i++) {
        const SCE_ChessMove move = moves.moves[i];
        //ret = SCE_MakeMove(ctx, move);
        ret = SCE_Search_MakeMove_Wrapper(ctx, ptr_engine, move);
        if (ret != SCE_SUCCESS) {
            continue;
        }

        // LMR
        int reduction = 0;
        if ((ptr_ctrl->use_lmr) &&
            (depth > 2) &&
            (legal_move_count >= 3) &&
            !(move & SCE_CHESSMOVE_FLAG_CAPTURE) &&
            !(move & SCE_CHESSMOVE_FLAG_FILTER_PROMOTION) &&
            (move != ptr_engine->killer_moves[ply][0]) &&
            (move != ptr_engine->killer_moves[ply][1]) &&
            !(is_in_check)) {
                const bool gives_check = SCE_IsSquareAttacked(ctx, ctx->board.bitboards[ctx->board.to_move == WHITE ? W_KING : B_KING], ctx->board.to_move == WHITE ? BLACK : WHITE);

                if (!gives_check) {
                    int r_idx = legal_move_count < 64 ? legal_move_count : 63;
                    reduction = ctx->precomputation_tables->lmr_table[depth][r_idx];
                    reduction += ptr_ctrl->lmr_bias;

                    // Reduction to negative depth not allowed.
                    if (reduction < 0) reduction = 0;
                    if (reduction >= (int)depth) reduction = depth - 1;
                }
        }

        int score = -SCE_Engine_AlphaBetaNegamax(ptr_engine, ctx, ptr_ctrl, depth-1-reduction, -beta, -alpha);
        if (reduction > 0 && score > alpha) {
            // Reduced search beat alpha beta unexpectedly
            score = -SCE_Engine_AlphaBetaNegamax(ptr_engine, ctx, ptr_ctrl, depth-1, -beta, -alpha);
        }

        ret = SCE_UnmakeMove(ctx);
        assert(ret == SCE_SUCCESS);

        if (ptr_engine->stop_searching) {
            return DUMMY_VALUE_FROM_STOPPING_SEARCH;
        }

        if (ply == 0 && (ctx->root_best_move == EMPTY_MOVE || score > alpha)) {
            // Root: seed with the first legal move, then track improvements (beta cutoffs included).
            ctx->root_best_move = move;
        }

        if (score >= beta) { 
            if (score > SCE_MATE_THRESHOLD) {
                SCE_Engine_AddTransposition(ptr_engine, ctx->board.zobrist_hash, score + ply, depth, move, SCE_TF_BETA);
            } else if (score < -SCE_MATE_THRESHOLD) {
                SCE_Engine_AddTransposition(ptr_engine, ctx->board.zobrist_hash, score - ply, depth, move, SCE_TF_BETA);
            } else {
                SCE_Engine_AddTransposition(ptr_engine, ctx->board.zobrist_hash, score, depth, move, SCE_TF_BETA);
            }
            const int flag = move SCE_CHESSMOVE_GET_FLAG;
            if (!(flag & SCE_CHESSMOVE_FLAG_CAPTURE) && ply < SCE_MAX_PLY) {
                // Add to killer moves (only if move is not in the killer move)
                if (ptr_engine->killer_moves[ply][0] != move) {
                    ptr_engine->killer_moves[ply][1] = ptr_engine->killer_moves[ply][0];
                    ptr_engine->killer_moves[ply][0] = move;
                }
            }
            return beta;
        }
        if (score > alpha) { 
            alpha = score;
            best_move = move;
        }
        legal_move_count++;
    }
    if (legal_move_count == 0) {
        // Check again, since legal move count ended up being 0.
        if (is_in_check) {
            const int ply = ctx->current_search_depth - depth;
            return SCE_EVAL_CHECKMATE + ply;
        } else {
            return SCE_EVAL_DRAW;
        }
    }

    const uint8_t flag = alpha <= alpha_original ? SCE_TF_ALPHA : SCE_TF_EXACT;
    if (alpha > SCE_MATE_THRESHOLD) {
        SCE_Engine_AddTransposition(ptr_engine, ctx->board.zobrist_hash, alpha + ply, depth, best_move == EMPTY_MOVE ? 0U : (SCE_ChessMove) best_move, flag);
    } else if (alpha < -SCE_MATE_THRESHOLD) {
        SCE_Engine_AddTransposition(ptr_engine, ctx->board.zobrist_hash, alpha - ply, depth, best_move == EMPTY_MOVE ? 0U : (SCE_ChessMove) best_move, flag);
    } else {
        SCE_Engine_AddTransposition(ptr_engine, ctx->board.zobrist_hash, alpha, depth, best_move == EMPTY_MOVE ? 0U : (SCE_ChessMove) best_move, flag);
    }

    return alpha;
}

SCE_ChessMove SCE_Engine_AlphaBetaBestMove(SCE_Engine * ptr_engine, SCE_Context* ctx, const SCE_Engine_SearchControl * ptr_ctrl) {
    int alpha = SCE_ALPHA_INITIAL;
    int beta = SCE_BETA_INITIAL;
    int best_score = SCE_ALPHA_INITIAL;
    SCE_ChessMove best_move = EMPTY_MOVE;

    // Zobrist-Transposition-Table Lookup
    // bool transposition_data_exists = SCE_Engine_GetTranspositionData(&transposition_data, ptr_engine, ctx->board.zobrist_hash);
    // if (transposition_data_exists) {
    //     best_move = SCE_TT_GET_MOVE(transposition_data);
    // }

    // Move generation
    SCE_ChessMoveList moves;
    SCE_Return ret;
    ret = SCE_ChessMoveList_clear(&moves);
    assert(ret == SCE_SUCCESS);
    ret = SCE_GeneratePseudoLegalMoves(&moves, ctx, false);
    assert(ret == SCE_SUCCESS);
    // For root, ply is zero.
    ret = SCE_Engine_OrderMove_MVVLVA(&moves, ptr_engine, &ctx->board, best_move, 0);
    assert(ret == SCE_SUCCESS);

    for (uint i = 0U; i < moves.count; i++) {
        const SCE_ChessMove move = moves.moves[i];
        ret = SCE_Search_MakeMove_Wrapper(ctx, ptr_engine, move);
        if (ret != SCE_SUCCESS) {
            continue;
        }
        ctx->current_search_depth = ctx->depth-1;
        const int score = -SCE_Engine_AlphaBetaNegamax(ptr_engine, ctx, ptr_ctrl, ctx->depth-1, -beta, -alpha);

        ret = SCE_UnmakeMove(ctx);
        assert(ret == SCE_SUCCESS);

        if (ptr_engine->stop_searching) return DUMMY_VALUE_FROM_STOPPING_SEARCH;

        if (score > best_score) {
            best_score = score;
            best_move = move;
        }

        if (score > alpha) {
            alpha = score;
        }
    }

    return best_move;
}

SCE_ChessMove SCE_Engine_IterativeDeepeningAlphaBetaBestMove(
    SCE_Engine* ptr_engine, 
    SCE_Context* ctx, 
    SCE_Engine_SearchControl* ptr_ctrl
) {
    SCE_ChessMove last_completed_best_move = EMPTY_MOVE;
    SCE_ChessMove current_depth_best_move = EMPTY_MOVE;
    int predicted_score = 0;
    ctx->root_best_move = EMPTY_MOVE;

    for (uint iter_depth = ptr_ctrl->start_depth; iter_depth <= ctx->depth; iter_depth++) {
        int alpha = SCE_ALPHA_INITIAL;
        int beta = SCE_BETA_INITIAL;

        // Apply aspiration window for depth > start_depth
        if (ptr_ctrl->aspirated_search_delta > 0 && iter_depth > ptr_ctrl->start_depth) {
            int delta = ptr_ctrl->aspirated_search_delta;
            alpha = predicted_score - delta;
            beta = predicted_score + delta;
        }

        bool pass = false;
        while (!pass) {
            ctx->current_search_depth = iter_depth;
            
            SCE_Engine_AlphaBetaNegamax(ptr_engine, ctx, ptr_ctrl, iter_depth, alpha, beta);

            // Time cutoff hit: Abort immediately and return last COMPLETED depth move
            if (ptr_engine->stop_searching) {
                if (last_completed_best_move != EMPTY_MOVE) return last_completed_best_move;
                if (current_depth_best_move != EMPTY_MOVE) return current_depth_best_move;
                return (SCE_ChessMove) ctx->root_best_move;
            }

            // Prefer the root move tracked by the search itself over the (evictable) TT entry.
            if (ctx->root_best_move != EMPTY_MOVE) {
                current_depth_best_move = (SCE_ChessMove) ctx->root_best_move;
            }

            uint64_t transposition_data;
            if (!SCE_Engine_GetTranspositionData(&transposition_data, ptr_engine, ctx->board.zobrist_hash)) {
                break; // Safety exit if TT doesn't contain root data
            }

            SCE_ChessMove tt_move = SCE_TT_GET_MOVE(transposition_data);
            if (tt_move != EMPTY_MOVE && ctx->root_best_move == EMPTY_MOVE) {
                current_depth_best_move = tt_move;
            }
            
            predicted_score = SCE_TT_GET_SCORE(transposition_data);

            if (ptr_ctrl->aspirated_search_delta > 0) {
                if (predicted_score <= alpha) {
                    // Fail-low: Open alpha lower to find true score
                    alpha = predicted_score - ptr_ctrl->aspirated_search_delta;
                    // If repeated fail-low, open up completely: alpha = SCE_ALPHA_INITIAL;
                } else if (predicted_score >= beta) {
                    // Fail-high: Open beta higher to find true score
                    beta = predicted_score + ptr_ctrl->aspirated_search_delta;
                    // If repeated fail-high, open up completely: beta = SCE_BETA_INITIAL;
                } else {
                    pass = true; // Score fell inside window
                }
            } else {
                pass = true;
            }
        }

        // Successfully completed iteration depth without interruption
        if (current_depth_best_move != EMPTY_MOVE) {
            last_completed_best_move = current_depth_best_move;
        }

        // Publish the completed iteration for the manager thread (live info output).
        // Data first, release fence, then flag — mirrors the lockless TT publish pattern.
        ptr_ctrl->score = predicted_score;
        ptr_ctrl->iter_depth = iter_depth;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        ptr_ctrl->score_update = true;
    }

    if (last_completed_best_move != EMPTY_MOVE) return last_completed_best_move;
    if (current_depth_best_move != EMPTY_MOVE) return current_depth_best_move;
    return (SCE_ChessMove) ctx->root_best_move;
}
