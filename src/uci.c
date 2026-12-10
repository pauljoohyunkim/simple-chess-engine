#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include <ctype.h>
#include <pthread.h>
#include <time.h>
#include "chess.h"
#include "uci.h"
#include "helper.h"
#include "eval/pst.h"
#include "eval/sef.h"
#include "eval/hcef.h"
#include "fen.h"

#define NPP_WEIGHT_STOP_LMR 2000

typedef unsigned int uint;

const unsigned int npp_count_to_depth_offset[] = {
    16,     // 0
    5,      // 1
    5,      // 2
    5,      // 3
    4,      // 4
    4,      // 5
    3,      // 6
    2,      // 7
    2,      // 8
    1,      // 9
    1,      // 10
    1,      // 11
    1,      // 12
    1,      // 13
    0,      // 14
    0,      // 15
    0,      // 16
};

static unsigned int calculate_npp_weight(const SCE_Context * ctx);
static void* SCE_Search_Thread_Wrapper(void* arg);
static void* SCE_Search_Manager_Thread(void* arg);

#define PROMO_TYPE_KNIGHT 0
#define PROMO_TYPE_BISHOP 1
#define PROMO_TYPE_ROOK 2
#define PROMO_TYPE_QUEEN 3
bool SCE_MoveToUCIString(SCE_ChessMove move, char uci_string[6]) {
    if (uci_string == NULL) return false;
    memset(uci_string, 0, 6);
    if (move == EMPTY_MOVE) {
        memset(uci_string, '0', 4);
        return true;
    }

    const uint src_idx = move SCE_CHESSMOVE_GET_SRC;
    const uint dst_idx = move SCE_CHESSMOVE_GET_DST;
    const int flag = move SCE_CHESSMOVE_GET_FLAG;

    SCE_Return ret = SCE_Bitboard_To_AN(uci_string, (1ULL << src_idx));
    if (ret != SCE_SUCCESS) return false;
    ret = SCE_Bitboard_To_AN(&uci_string[2], (1ULL << dst_idx));
    if (ret != SCE_SUCCESS) return false;

    if (flag & SCE_CHESSMOVE_FLAG_FILTER_PROMOTION) {
        const uint promo_type_idx = flag & ~(SCE_CHESSMOVE_FLAG_FILTER_PROMOTION | SCE_CHESSMOVE_FLAG_CAPTURE);
        switch (promo_type_idx) {
            case PROMO_TYPE_KNIGHT:
                uci_string[4] = 'n';
                break;
            case PROMO_TYPE_BISHOP:
                uci_string[4] = 'b';
                break;
            case PROMO_TYPE_ROOK:
                uci_string[4] = 'r';
                break;
            case PROMO_TYPE_QUEEN:
                uci_string[4] = 'q';
                break;
            default:
                return false;
        }
    }

    // By default, UCI expects lowercase strings.
    for (uint i = 0; i < 6; i++) {
        uci_string[i] = tolower(uci_string[i]);
    }

    return true;
}

SCE_ChessMove SCE_UCIStringToMove(const char * uci_string) {
    // UCI string has to be 4 or 5 (for promotion)
    if (strlen(uci_string) < 4) return EMPTY_MOVE;
    if (strlen(uci_string) > 5) return EMPTY_MOVE;

    char src_an[3] = { 0 };
    char dst_an[3] = { 0 };
    strncpy(src_an, uci_string, 2);
    strncpy(dst_an, &uci_string[2], 2);

    const int src_idx = SCE_AN_To_Idx(src_an);
    const int dst_idx = SCE_AN_To_Idx(dst_an);
    if (src_idx == UNASSIGNED || dst_idx == UNASSIGNED) return EMPTY_MOVE;

    int flag = 0;
    if (strlen(uci_string) == 5) {
        switch (uci_string[4]) {
            case 'n':
                flag = SCE_CHESSMOVE_FLAG_KNIGHT_PROMOTION;
                break;
            case 'b':
                flag = SCE_CHESSMOVE_FLAG_BISHOP_PROMOTION;
                break;
            case 'r':
                flag = SCE_CHESSMOVE_FLAG_ROOK_PROMOTION;
                break;
            case 'q':
                flag = SCE_CHESSMOVE_FLAG_QUEEN_PROMOTION;
                break;
            default:
                return EMPTY_MOVE;
        }
    }

    const SCE_ChessMove move = (src_idx SCE_CHESSMOVE_SET_SRC) | (dst_idx SCE_CHESSMOVE_SET_DST) | (flag SCE_CHESSMOVE_SET_FLAG);

    return move;
}

SCE_Return SCE_UCI_ParsePosition(SCE_Context* ctx, const char * line) {
    if (ctx == NULL || line == NULL) return SCE_INVALID_PARAM;
    if (strncmp(line, "position ", 9) != 0) return SCE_INVALID_PARAM;

    char line_cpy[BUFSIZ] = { 0 };
    strncpy(line_cpy, line, sizeof(line_cpy)-1);
    {
        // Replace newline with '\0'
        char* pos = strchr(line_cpy, '\n');
        if (pos) {
            *pos = '\0';
        }
    }

    // Separate out mandatory part and optional part
    char* moves_substr = strstr(line_cpy, "moves");
    if (moves_substr) {
        *(moves_substr-1) = '\0';
    }

    // Mandatory Part
    {
        char* saveptr = NULL;
        // "position"
        char* word = strtok_r(line_cpy, " ", &saveptr);
        // "fen" | "startpos"
        word = strtok_r(NULL, " ", &saveptr);
        if (strcmp(word, "fen") == 0) {
            char* fen_str = strtok_r(NULL, " ", &saveptr);
            SCE_Return ret = SCE_Chessboard_FEN_setup(ctx, fen_str);
            if (ret != SCE_SUCCESS) {
                return SCE_INVALID_PARAM;
            }
        } else if (strcmp(word, "startpos") == 0) {
            SCE_Return ret = SCE_Chessboard_FEN_setup(ctx, "rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1");
            if (ret != SCE_SUCCESS) {
                return SCE_INTERNAL_ERROR;
            }
        } else {
            return SCE_INVALID_PARAM;
        }
    }

    // Optional Moves
    if (moves_substr) {
        char moves_substr_cpy[BUFSIZ] = { 0 };
        strcpy(moves_substr_cpy, &moves_substr[6]);

        char* saveptr;
        char* move_str = strtok_r(moves_substr_cpy, " ", &saveptr);
        while (move_str) {
            const SCE_ChessMove ordered_move = SCE_UCIStringToMove(move_str);
            if (ordered_move == EMPTY_MOVE) continue;
            const uint ordered_move_src_idx = ordered_move SCE_CHESSMOVE_GET_SRC;
            const uint ordered_move_dst_idx = ordered_move SCE_CHESSMOVE_GET_DST;
            const int ordered_move_flag = ordered_move SCE_CHESSMOVE_GET_FLAG;

            // Before making move, need to generate legal moves and compare.
            SCE_ChessMoveList movelist;
            SCE_Return ret = SCE_ChessMoveList_clear(&movelist);
            if (ret != SCE_SUCCESS) return SCE_INTERNAL_ERROR;
            ret = SCE_GenerateLegalMoves(&movelist, ctx);
            if (ret != SCE_SUCCESS) return SCE_INVALID_PARAM;

            if (movelist.count == 0) return SCE_INVALID_PARAM;

            for (uint i = 0; i < movelist.count; i++) {
                const SCE_ChessMove move = movelist.moves[i];
                const uint src_idx = move SCE_CHESSMOVE_GET_SRC;
                const uint dst_idx = move SCE_CHESSMOVE_GET_DST;
                const int flag = move SCE_CHESSMOVE_GET_FLAG;

                if (src_idx != ordered_move_src_idx) continue;
                if (dst_idx != ordered_move_dst_idx) continue;
                if ((ordered_move_flag & SCE_CHESSMOVE_FLAG_FILTER_PROMOTION) & (flag & SCE_CHESSMOVE_FLAG_FILTER_PROMOTION)) {
                    // TODO: Promotion handling
                    // Check if last two bits are equivalent.
                    if ((ordered_move_flag & 3) != (flag & 3)) continue;

                    ret = SCE_MakeMove(ctx, move);
                    if (ret != SCE_SUCCESS) return SCE_INTERNAL_ERROR;
                    break;
                } else {
                    ret = SCE_MakeMove(ctx, move);
                    if (ret != SCE_SUCCESS) return SCE_INTERNAL_ERROR;
                    break;
                }
            }

            move_str = strtok_r(NULL, " ", &saveptr);
        }

    }

    return SCE_SUCCESS;
}

#define FUNC_IDX_SEF (0)
#define FUNC_IDX_HCEF (1)
SCE_Return SCE_UCI_ParseSetoption(SCE_UCI_Session* ptr_session, const char * line) {
    if (ptr_session == NULL || line == NULL) return SCE_INVALID_PARAM;

    if (strncmp(line, "setoption", 9) != 0) return SCE_INVALID_PARAM;
    char line_cpy[BUFSIZ] = { 0 };
    strncpy(line_cpy, line, sizeof(line_cpy)-1);
    {
        // Replace newline with '\0'
        char* pos = strchr(line_cpy, '\n');
        if (pos) {
            *pos = '\0';
        }
    }

    char* saveptr = NULL;
    char* word = strtok_r(line_cpy, " ", &saveptr);         // "setoption"
    word = strtok_r(NULL, " ", &saveptr);
    if (word && (strcmp(word, "name") == 0)) {
        word = strtok_r(NULL, " ", &saveptr);

        // word now contains the name of the variable.

        // Options:
        // 1. DynamicDeepening
        if (strcmp(word, "DynamicDeepening") == 0) {
            word = strtok_r(NULL, " ", &saveptr);
            if (word == NULL || strcmp(word, "value") != 0) return SCE_INVALID_PARAM;
            word = strtok_r(NULL, " ", &saveptr);
            if (word) {
                // '1' , 'yes', 'on', 'true' or 'enabled'
                if (strcmp(word, "1") == 0 ||
                    strcmp(word, "yes") == 0 ||
                    strcmp(word, "on") == 0 ||
                    strcmp(word, "true") == 0 ||
                    strcmp(word, "enabled") == 0) {
                    ptr_session->use_dynamic_deepening = true;
                } else if (strcmp(word, "0") == 0 ||
                           strcmp(word, "no") == 0 ||
                           strcmp(word, "off") == 0 ||
                           strcmp(word, "false") == 0 ||
                           strcmp(word, "disabled") == 0) {
                    ptr_session->use_dynamic_deepening = false;
                } else {
                    return SCE_INVALID_PARAM;
                }
            } else {
                return SCE_INVALID_PARAM;
            }
        } else if (strcmp(word, "EvalFunc") == 0) {
            word = strtok_r(NULL, " ", &saveptr);
            if (word == NULL || strcmp(word, "value") != 0) return SCE_INVALID_PARAM;
            word = strtok_r(NULL, " ", &saveptr);
            if (word) {
                const uint func_idx = atoi(word);
                switch (func_idx) {
                    case FUNC_IDX_SEF:
                        {
                            SCE_Return ret = SCE_Engine_release(ptr_session->ptr_engine);
                            if (ret != SCE_SUCCESS) return SCE_INTERNAL_ERROR;
                            ret = SCE_Engine_init(ptr_session->ctx, ptr_session->ptr_engine, SCE_Eval_SimplifiedEvaluationFunction, SCE_DeltaEval_HandcraftedEvaluationFunction, UCI_TT_TABLE_LOG_2_SIZE);
                            if (ret != SCE_SUCCESS) return SCE_INTERNAL_ERROR;
                        }
                        break;
                    case FUNC_IDX_HCEF:
                        {
                            SCE_Return ret = SCE_Engine_release(ptr_session->ptr_engine);
                            if (ret != SCE_SUCCESS) return SCE_INTERNAL_ERROR;
                            ret = SCE_Engine_init(ptr_session->ctx, ptr_session->ptr_engine, SCE_Eval_HandcraftedEvaluationFunction, SCE_DeltaEval_HandcraftedEvaluationFunction, UCI_TT_TABLE_LOG_2_SIZE);
                            if (ret != SCE_SUCCESS) return SCE_INTERNAL_ERROR;
                        }
                        break;
                    default:
                        return SCE_INVALID_PARAM;
                }
            } else {
                return SCE_INVALID_PARAM;
            }

        } else if (strcmp(word, "Threads") == 0) {
            word = strtok_r(NULL, " ", &saveptr);
            if (word == NULL || strcmp(word, "value") != 0) return SCE_INVALID_PARAM;
            word = strtok_r(NULL, " ", &saveptr);
            if (word) {
                int threads = atoi(word);
                if (threads < 1) threads = 1;
                if (threads > 1024) threads = 1024;
                ptr_session->n_helper_threads = threads;
            } else {
                return SCE_INVALID_PARAM;
            }
        } else if (strcmp(word, "AspirationWindowDelta") == 0) {
            word = strtok_r(NULL, " ", &saveptr);
            if (word == NULL || strcmp(word, "value") != 0) return SCE_INVALID_PARAM;
            word = strtok_r(NULL, " ", &saveptr);
            if (word) {
                int delta = atoi(word);
                if (delta < 0) delta = 0;
                if (delta > 100) delta = 100;
                ptr_session->ptr_master_ctrl->aspirated_search_delta = delta;
            } else {
                return SCE_INVALID_PARAM;
            }
        } else {
            return SCE_INVALID_PARAM;
        }

    } else {
        return SCE_INVALID_PARAM;
    }

    return SCE_SUCCESS;
}

static void* SCE_Search_Thread_Wrapper(void* arg) {
    if (arg == NULL) return NULL;
    SCE_UCI_SearchTask* task = (SCE_UCI_SearchTask*) arg;

    // Run the search here.
    const SCE_ChessMove move = SCE_Engine_IterativeDeepeningAlphaBetaBestMove(task->ptr_engine, &task->ctx, &task->ctrl);
    if (task->role == SEARCH_TASK_MASTER) {
        // Master finished. Tell helpers to quit.
        task->ptr_engine->stop_searching = true;
        *task->ptr_move = move;
    }
    #if NODE_COUNT
    pthread_mutex_lock(task->ptr_stdout_mutex);
    printf("info string %s node count: %lu\n", task->role == SEARCH_TASK_MASTER ? "master" : "helper", task->ctx.node_count);
    pthread_mutex_unlock(task->ptr_stdout_mutex);
    #endif
    // Master task is kept alive so the manager thread can finish reading its published
    // search state; the manager frees it after joining. Helpers are freed here.
    if (task->role != SEARCH_TASK_MASTER) {
        free(task);
    }

    return NULL;
}

static unsigned int calculate_npp_weight(const SCE_Context * ctx) {
    if (ctx == NULL) return 0;

    unsigned int val = 0;
    val += KNIGHT_WEIGHT * COUNT_SET_BITS(ctx->board.bitboards[W_KNIGHT] | ctx->board.bitboards[B_KNIGHT]);
    val += BISHOP_WEIGHT * COUNT_SET_BITS(ctx->board.bitboards[W_BISHOP] | ctx->board.bitboards[B_BISHOP]);
    val += ROOK_WEIGHT * COUNT_SET_BITS(ctx->board.bitboards[W_ROOK] | ctx->board.bitboards[B_ROOK]);
    val += QUEEN_WEIGHT * COUNT_SET_BITS(ctx->board.bitboards[W_QUEEN] | ctx->board.bitboards[B_QUEEN]);

    return val;
}

// Reconstructs the principal variation up to `depth` plies from the transposition table
// and prints a single "info depth ... score cp ... pv ..." line. Must be called with
// session->stdout_mutex held. Concurrent TT mutation is tolerated via checksum validation.
static void SCE_UCI_PrintPVLine(const SCE_UCI_Session* session, unsigned int depth, int score) {
    char uci_str[6] = { 0 };
    SCE_Context ctx_pv;
    memcpy(&ctx_pv, session->ctx, sizeof(SCE_Context));
    SCE_ChessMoveList pv_movelist;
    SCE_ChessMoveList_clear(&pv_movelist);

    for (uint8_t current_depth = 0; current_depth < depth; current_depth++) {
        uint64_t transposition_data = 0U;
        const uint64_t zobrist_hash = SCE_Chessboard_ComputeZobristHash(&ctx_pv);
        if (!SCE_Engine_GetTranspositionData(&transposition_data, session->ptr_engine, zobrist_hash) ||
            transposition_data == 0ULL) {
            break;
        }
        const SCE_ChessMove best_move = SCE_TT_GET_MOVE(transposition_data);
        if (best_move == EMPTY_MOVE) {
            break;
        }
        if (SCE_AddToMoveList(best_move, &pv_movelist) != SCE_SUCCESS) {
            break;
        }
        if (SCE_MakeMove(&ctx_pv, best_move) != SCE_SUCCESS) {
            break;
        }
    }

    printf("info depth %u score cp %d pv ", depth, score);
    for (unsigned int move_count = 0; move_count < pv_movelist.count; move_count++) {
        SCE_MoveToUCIString(pv_movelist.moves[move_count], uci_str);
        printf("%s ", uci_str);
        memset(uci_str, '\0', sizeof(uci_str));
    }
    printf("\n");
}

// Last-resort move choice: first legal move of the root position, preferring captures/promotions.
// Used only when the search failed to produce a move, so we never send "0000".
static SCE_ChessMove SCE_UCI_FallbackMove(SCE_UCI_Session* session) {
    SCE_ChessMove fallback = EMPTY_MOVE;
    pthread_mutex_lock(&session->context_mutex);
    SCE_Context* tmp = (SCE_Context*) aligned_alloc(64, (sizeof(SCE_Context) + 63) & ~(size_t)63);
    if (tmp != NULL) {
        memcpy(tmp, session->ctx, sizeof(SCE_Context));
        SCE_ChessMoveList moves;
        if (SCE_ChessMoveList_clear(&moves) == SCE_SUCCESS &&
            SCE_GeneratePseudoLegalMoves(&moves, tmp, false) == SCE_SUCCESS) {
            for (uint i = 0U; i < moves.count; i++) {
                const SCE_ChessMove m = moves.moves[i];
                if (SCE_MakeMove(tmp, m) != SCE_SUCCESS) continue;
                SCE_UnmakeMove(tmp);
                if (fallback == EMPTY_MOVE) fallback = m;
                if (m & (SCE_CHESSMOVE_FLAG_CAPTURE | SCE_CHESSMOVE_FLAG_FILTER_PROMOTION)) {
                    fallback = m;
                    break;
                }
            }
        }
        free(tmp);
    }
    pthread_mutex_unlock(&session->context_mutex);
    return fallback;
}

static void* SCE_Search_Manager_Thread(void* arg) {
    struct timespec start, end;
    clock_gettime(CLOCK_MONOTONIC, &start);

    SCE_UCI_Session* session = (SCE_UCI_Session*) arg;
    SCE_ChessMove move = EMPTY_MOVE;
    SCE_UCI_SearchTask* master_task = NULL;
    bool retry = false;

    pthread_mutex_lock(&session->context_mutex);
    unsigned int npp_count = COUNT_SET_BITS(SCE_Chessboard_Occupancy(session->ctx) & ~session->ctx->board.bitboards[W_PAWN] & ~session->ctx->board.bitboards[B_PAWN]);
    npp_count = npp_count > 16 ? 16 : npp_count;
    const unsigned int depth = session->depth;
    const unsigned int n_helper_threads = session->n_helper_threads;
    const unsigned int npp_weight = calculate_npp_weight(session->ctx);
    const uint8_t search_depth = depth + (session->use_dynamic_deepening ? npp_count_to_depth_offset[npp_count] : 0);
    pthread_mutex_unlock(&session->context_mutex);

    pthread_t helper_threads[SCE_MAX_THREADS] = { 0 };
    pthread_t master_thread;
    lazy_smp_search:
    // Reset shared publication state for this attempt.
    // Honor a user "stop" that arrived before this point instead of wiping it.
    session->ptr_engine->stop_searching = __atomic_load_n(&session->stop_requested, __ATOMIC_ACQUIRE) != 0;
    if (master_task) {
        master_task->ctrl.score_update = false;
    }
    for (uint i = 0; i < n_helper_threads; i++) {
        // Helper thread
        size_t task_alloc_size = sizeof(SCE_UCI_SearchTask);
        task_alloc_size = (task_alloc_size + 63) & ~63;
        //SCE_UCI_SearchTask* task = (SCE_UCI_SearchTask*) malloc(sizeof(SCE_UCI_SearchTask));
        SCE_UCI_SearchTask* task = (SCE_UCI_SearchTask*) aligned_alloc(64, task_alloc_size);
        //SCE_UCI_SearchTask* task = (SCE_UCI_SearchTask*) malloc(sizeof(SCE_UCI_SearchTask));
        if (!task) {
            pthread_mutex_lock(&session->stdout_mutex);
            printf("info string Could not create thread #%d\n", i);
            pthread_mutex_unlock(&session->stdout_mutex);
            continue;
        }
        pthread_mutex_lock(&session->context_mutex);
        memcpy(&task->ctx, session->ctx, sizeof(SCE_Context));
        pthread_mutex_unlock(&session->context_mutex);
        task->ctx.depth = search_depth;
        task->ptr_engine = session->ptr_engine;
        task->ptr_stdout_mutex = &session->stdout_mutex;
        task->role = SEARCH_TASK_HELPER;
        task->ctrl.start_depth = 1 + (i % 4);
        if (i % 4 == 0) {
            task->ctrl.use_lmr = false;     // Safety
        } else {
            task->ctrl.use_lmr = true;
            task->ctrl.lmr_bias = 1 + (i % 2);
        }
	task->ctrl.use_nmp = true;
	task->ctrl.nmp_reduction = 3;

        // In the case of dynamic deepening with npp weight small, override the use of LMR.
        if (session->use_dynamic_deepening && npp_weight < NPP_WEIGHT_STOP_LMR) {
            task->ctrl.use_lmr = false;
        }

        pthread_create(&helper_threads[i], NULL, SCE_Search_Thread_Wrapper, (void*) task);
    }

    {
        // Main thread
        size_t task_alloc_size = sizeof(SCE_UCI_SearchTask);
        task_alloc_size = (task_alloc_size + 63) & ~63;
        SCE_UCI_SearchTask* task = (SCE_UCI_SearchTask*) aligned_alloc(64, task_alloc_size);
        // TODO: Handle task == NULL, where it would join the helper threads as well.
        pthread_mutex_lock(&session->context_mutex);
        memcpy(&task->ctx, session->ctx, sizeof(SCE_Context));
        pthread_mutex_unlock(&session->context_mutex);
        task->ctx.depth = search_depth;
        task->ptr_engine = session->ptr_engine;
        task->ptr_stdout_mutex = &session->stdout_mutex;
        task->role = SEARCH_TASK_MASTER;
        task->ptr_move = &move;
        task->ctrl = *session->ptr_master_ctrl;

        // In the case of dynamic deepening with npp weight small, override the use of LMR.
        if (session->use_dynamic_deepening && npp_weight < NPP_WEIGHT_STOP_LMR) {
            task->ctrl.use_lmr = false;
        }
	task->ctrl = *session->ptr_master_ctrl;
        task->ctrl.score_update = false;

        master_task = task;
        pthread_create(&master_thread, NULL, SCE_Search_Thread_Wrapper, (void*) task);
    }

    // Poll the master's published search state and emit live info lines as depths complete.
    // The master sets stop_searching = true once the search has fully returned.
    {
        struct timespec poll_delay = { 0, 100000 }; // 100 microseconds
        for (;;) {
            if (master_task->ctrl.score_update) {
                __atomic_thread_fence(__ATOMIC_ACQUIRE);
                const int live_score = master_task->ctrl.score;
                const unsigned int live_depth = master_task->ctrl.iter_depth;
                master_task->ctrl.score_update = false;

                pthread_mutex_lock(&session->stdout_mutex);
                SCE_UCI_PrintPVLine(session, live_depth, live_score);
                pthread_mutex_unlock(&session->stdout_mutex);
            }
            if (session->ptr_engine->stop_searching) {
                break;
            }
            nanosleep(&poll_delay, NULL);
        }
    }

    for (unsigned int i = 0; i < n_helper_threads; i++) {
        pthread_join(helper_threads[i], NULL);
    }
    pthread_join(master_thread, NULL);
    free(master_task);
    master_task = NULL;

    bool first_try_lmr = session->ptr_master_ctrl->use_lmr;
    if (move == EMPTY_MOVE && retry == false && first_try_lmr == true &&
        !__atomic_load_n(&session->stop_requested, __ATOMIC_ACQUIRE)) {
        // Search failed. Redo the search but disable LMR
        // (skipped if the user issued "stop": do not relaunch a stopped search)
        session->ptr_master_ctrl->use_lmr = false;
        retry = true;
        pthread_mutex_lock(&session->stdout_mutex);
        printf("info string Search failure. Retrying without LMR\n");
        pthread_mutex_unlock(&session->stdout_mutex);
        goto lazy_smp_search;
    }
    if (retry == true) {
        // Restore setting
        session->ptr_master_ctrl->use_lmr = first_try_lmr;
    }

    clock_gettime(CLOCK_MONOTONIC, &end);
    double exe_time = (end.tv_sec - start.tv_sec) + (end.tv_nsec - start.tv_nsec) / 1000000000.0;

    if (move == EMPTY_MOVE) {
        move = SCE_UCI_FallbackMove(session);
        pthread_mutex_lock(&session->stdout_mutex);
        printf("info string Search returned no move. Using fallback legal move\n");
        pthread_mutex_unlock(&session->stdout_mutex);
    }

    char uci_str[6] = { 0 };
    // The principal variation is now streamed live during the search (see poll loop above),
    // so no end-of-search PV reconstruction is needed here.


    memset(uci_str, '\0', sizeof(uci_str));
    if (SCE_MoveToUCIString(move, uci_str)) {
        pthread_mutex_lock(&session->stdout_mutex);
        printf("info string Search took %f seconds\n", exe_time);
        printf("bestmove %s\n", uci_str);
        pthread_mutex_unlock(&session->stdout_mutex);
    }

    __atomic_store_n(&session->search_active, 0, __ATOMIC_RELEASE);
    return NULL;
}

SCE_Return SCE_UCI_ParseGo(SCE_UCI_Session* session, const char * line) {
    if (session == NULL || line == NULL) return SCE_INVALID_PARAM;
    if (strncmp(line, "go", 2) != 0) return SCE_INVALID_PARAM;
    char line_cpy[BUFSIZ] = { 0 };
    strncpy(line_cpy, line, sizeof(line_cpy)-1);
    {
        // Replace newline with '\0'
        char* pos = strchr(line_cpy, '\n');
        if (pos) {
            *pos = '\0';
        }
    }

    int depth;
    {
        // TODO: Parse other options
        // For now only parse depth command.
        char* saveptr = NULL;
        char* word = strtok_r(line_cpy, " ", &saveptr);         // "go"
        word = strtok_r(NULL, " ", &saveptr);
        if (word && (strcmp(word, "depth") == 0)) {
            // Depth
            word = strtok_r(NULL, " ", &saveptr);
            depth = atoi(word);
        } else {
            return SCE_INVALID_PARAM;
        }
    }

    __atomic_store_n(&session->stop_requested, 0, __ATOMIC_RELEASE);
    session->ptr_engine->stop_searching = false;
    session->depth = depth;

    {
        pthread_t search_manager;
        __atomic_store_n(&session->search_active, 1, __ATOMIC_RELEASE);
        pthread_create(&search_manager, NULL, SCE_Search_Manager_Thread, (void*) session);
        pthread_detach(search_manager);
    }


    return SCE_SUCCESS;
}
