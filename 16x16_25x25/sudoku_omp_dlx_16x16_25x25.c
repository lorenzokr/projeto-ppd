#define _POSIX_C_SOURCE 200809L

#include <omp.h>

#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

#define MAX_N 25
#define MAX_CELLS (MAX_N * MAX_N)
#define MAX_CONSTRAINTS (4 * MAX_CELLS)
#define MAX_CANDIDATE_ROWS (MAX_CELLS * MAX_N)
#define MAX_DLX_NODES (1 + MAX_CONSTRAINTS + 4 * MAX_CANDIDATE_ROWS)

static int SUDOKU_N;
static int BOX_SIZE;
static int CELL_COUNT;
static uint32_t FULL_MASK;

typedef struct {
    unsigned char input[MAX_CELLS];
    unsigned char expected[MAX_CELLS];
    unsigned char solution[MAX_CELLS];
    int status;
} Puzzle;

enum {
    PUZZLE_PENDING = 0,
    PUZZLE_SOLVED,
    PUZZLE_INVALID,
    PUZZLE_UNSOLVABLE,
    PUZZLE_INCORRECT,
    PUZZLE_MEMORY_ERROR
};

/*
 * Dancing Links (Algorithm X).
 * Cada possibilidade (linha, coluna, valor) cobre quatro restricoes:
 * 1) uma atribuicao por celula;
 * 2) cada valor uma vez em cada linha;
 * 3) cada valor uma vez em cada coluna;
 * 4) cada valor uma vez em cada bloco.
 *
 * Os vetores sao reutilizados pela thread entre varios Sudokus.
 * Tipos reduzidos (uint16_t) para caber melhor em cache no 25x25.
 */
typedef struct {
    uint16_t left[MAX_DLX_NODES];
    uint16_t right[MAX_DLX_NODES];
    uint16_t up[MAX_DLX_NODES];
    uint16_t down[MAX_DLX_NODES];
    uint16_t column[MAX_DLX_NODES];
    uint16_t row_id[MAX_DLX_NODES];
    uint16_t column_size[MAX_CONSTRAINTS + 1];

    uint16_t candidate_pos[MAX_CANDIDATE_ROWS];
    unsigned char candidate_value[MAX_CANDIDATE_ROWS];
    uint16_t selected_rows[MAX_CELLS];

    uint16_t node_count;
    uint16_t row_count;
    uint16_t column_count;
    uint16_t solution_depth;
} Dlx;

static int symbol_to_number(char symbol)
{
    if (symbol == '.')
        return 0;
    if (symbol >= '1' && symbol <= '9')
        return symbol - '0';
    if (symbol >= 'A' && symbol <= 'P')
        return symbol - 'A' + 10;
    return -1;
}

static char number_to_symbol(unsigned char value)
{
    if (value >= 1 && value <= 9)
        return (char)('0' + value);
    if (value >= 10 && value <= 25)
        return (char)('A' + value - 10);
    return '?';
}

static int configure_dimensions(size_t cell_count)
{
    if (cell_count == 16u * 16u) {
        SUDOKU_N = 16;
        BOX_SIZE = 4;
    } else if (cell_count == 25u * 25u) {
        SUDOKU_N = 25;
        BOX_SIZE = 5;
    } else {
        fprintf(stderr,
                "Erro: dimensao nao suportada (%zu caracteres). "
                "Aceitos: 256 (16x16) ou 625 (25x25).\n",
                cell_count);
        return 0;
    }

    CELL_COUNT = SUDOKU_N * SUDOKU_N;
    FULL_MASK = ((1u << (SUDOKU_N + 1)) - 1u) & ~1u;
    return 1;
}

static int box_index(int row, int col)
{
    return (row / BOX_SIZE) * BOX_SIZE + (col / BOX_SIZE);
}

static void dlx_initialize(Dlx *dlx)
{
    dlx->column_count = (uint16_t)(4 * CELL_COUNT);
    dlx->node_count = dlx->column_count;
    dlx->row_count = 0;
    dlx->solution_depth = 0;

    dlx->left[0] = dlx->column_count;
    dlx->right[0] = (dlx->column_count > 0) ? 1 : 0;

    for (int c = 1; c <= (int)dlx->column_count; ++c) {
        dlx->left[c] = (uint16_t)(c - 1);
        dlx->right[c] = (c == (int)dlx->column_count) ? 0 : (uint16_t)(c + 1);
        dlx->up[c] = (uint16_t)c;
        dlx->down[c] = (uint16_t)c;
        dlx->column[c] = (uint16_t)c;
        dlx->column_size[c] = 0;
    }
}

/* Adiciona uma possibilidade (r,c,valor) como uma linha de quatro nos.
 * Retorna o indice do primeiro no da linha (ou 0 em caso de overflow). */
static uint16_t dlx_add_candidate(Dlx *dlx, int pos, int value)
{
    if (dlx->row_count >= MAX_CANDIDATE_ROWS ||
        (int)dlx->node_count + 4 >= MAX_DLX_NODES)
        return 0;

    int row = pos / SUDOKU_N;
    int col = pos % SUDOKU_N;
    int box = box_index(row, col);
    int n2 = CELL_COUNT;
    int value_index = value - 1;

    uint16_t constraints[4] = {
        (uint16_t)(pos + 1),
        (uint16_t)(n2 + row * SUDOKU_N + value_index + 1),
        (uint16_t)(2 * n2 + col * SUDOKU_N + value_index + 1),
        (uint16_t)(3 * n2 + box * SUDOKU_N + value_index + 1)
    };

    uint16_t candidate_id = dlx->row_count++;
    dlx->candidate_pos[candidate_id] = (uint16_t)pos;
    dlx->candidate_value[candidate_id] = (unsigned char)value;

    uint16_t first = 0;
    uint16_t last = 0;

    for (int k = 0; k < 4; ++k) {
        uint16_t c = constraints[k];
        uint16_t node = ++dlx->node_count;

        dlx->column[node] = c;
        dlx->row_id[node] = candidate_id;

        /* Insere o no no final da lista vertical da coluna c. */
        dlx->up[node] = dlx->up[c];
        dlx->down[node] = c;
        dlx->down[dlx->up[c]] = node;
        dlx->up[c] = node;
        ++dlx->column_size[c];

        /* Mantem os quatro nos desta possibilidade em lista circular. */
        if (first == 0) {
            first = node;
            last = node;
            dlx->left[node] = node;
            dlx->right[node] = node;
        } else {
            dlx->left[node] = last;
            dlx->right[node] = first;
            dlx->right[last] = node;
            dlx->left[first] = node;
            last = node;
        }
    }

    return first;
}

static void dlx_cover(Dlx *dlx, uint16_t c)
{
    dlx->right[dlx->left[c]] = dlx->right[c];
    dlx->left[dlx->right[c]] = dlx->left[c];

    for (uint16_t i = dlx->down[c]; i != c; i = dlx->down[i]) {
        for (uint16_t j = dlx->right[i]; j != i; j = dlx->right[j]) {
            dlx->down[dlx->up[j]] = dlx->down[j];
            dlx->up[dlx->down[j]] = dlx->up[j];
            --dlx->column_size[dlx->column[j]];
        }
    }
}

static void dlx_uncover(Dlx *dlx, uint16_t c)
{
    for (uint16_t i = dlx->up[c]; i != c; i = dlx->up[i]) {
        for (uint16_t j = dlx->left[i]; j != i; j = dlx->left[j]) {
            ++dlx->column_size[dlx->column[j]];
            dlx->down[dlx->up[j]] = j;
            dlx->up[dlx->down[j]] = j;
        }
    }

    dlx->right[dlx->left[c]] = c;
    dlx->left[dlx->right[c]] = c;
}

/* Escolhe a restricao ainda aberta com menos possibilidades (heuristica MRV). */
static uint16_t dlx_choose_column(const Dlx *dlx)
{
    uint16_t best = 0;
    uint16_t best_size = UINT16_MAX;

    for (uint16_t c = dlx->right[0]; c != 0; c = dlx->right[c]) {
        uint16_t size = dlx->column_size[c];
        if (size < best_size) {
            best = c;
            best_size = size;
            if (size <= 1)
                break;
        }
    }

    return best;
}

/* Seleciona uma linha candidata.
 * IMPORTANTE: assume que a coluna do proprio 'node' JA foi coberta pelo caller.
 * Aqui cobrimos apenas as outras 3 colunas da linha. */
static void dlx_select_row(Dlx *dlx, uint16_t node, uint16_t depth)
{
    dlx->selected_rows[depth] = dlx->row_id[node];
    for (uint16_t j = dlx->right[node]; j != node; j = dlx->right[j])
        dlx_cover(dlx, dlx->column[j]);
}

static int dlx_search(Dlx *dlx, uint16_t depth)
{
    if (dlx->right[0] == 0) {
        dlx->solution_depth = depth;
        return 1;
    }

    uint16_t c = dlx_choose_column(dlx);
    if (c == 0 || dlx->column_size[c] == 0)
        return 0;

    dlx_cover(dlx, c);

    for (uint16_t r = dlx->down[c]; r != c; r = dlx->down[r]) {
        if (depth >= (uint16_t)CELL_COUNT) {
            dlx_uncover(dlx, c);
            return 0;
        }

        dlx_select_row(dlx, r, depth);

        if (dlx_search(dlx, (uint16_t)(depth + 1)))
            return 1;

        for (uint16_t j = dlx->left[r]; j != r; j = dlx->left[j])
            dlx_uncover(dlx, dlx->column[j]);
    }

    dlx_uncover(dlx, c);
    return 0;
}

/* Propaga singles (naked/hidden) nas mascaras.
 * Reduz muito o trabalho do DLX no 25x25 ao fixar celulas deterministicas.
 * Retorna 0 em contradicao (sem solucao), 1 caso contrario. */
static int propagate_singles(unsigned char grid[MAX_CELLS],
                             uint32_t row_mask[MAX_N],
                             uint32_t col_mask[MAX_N],
                             uint32_t box_mask[MAX_N])
{
    int changed = 1;
    while (changed) {
        changed = 0;

        /* Naked singles. */
        for (int pos = 0; pos < CELL_COUNT; ++pos) {
            if (grid[pos] != 0)
                continue;
            int row = pos / SUDOKU_N;
            int col = pos % SUDOKU_N;
            int box = box_index(row, col);
            uint32_t candidates = FULL_MASK & ~(row_mask[row] | col_mask[col] | box_mask[box]);
            if (candidates == 0)
                return 0;
            if ((candidates & (candidates - 1u)) != 0)
                continue;
            int value = __builtin_ctz(candidates);
            grid[pos] = (unsigned char)value;
            uint32_t bit = 1u << value;
            row_mask[row] |= bit;
            col_mask[col] |= bit;
            box_mask[box] |= bit;
            changed = 1;
        }

        /* Hidden singles em linhas. */
        for (int row = 0; row < SUDOKU_N; ++row) {
            for (int value = 1; value <= SUDOKU_N; ++value) {
                uint32_t bit = 1u << value;
                if (row_mask[row] & bit)
                    continue;
                int found_pos = -1;
                int count = 0;
                for (int col = 0; col < SUDOKU_N; ++col) {
                    int pos = row * SUDOKU_N + col;
                    if (grid[pos] != 0)
                        continue;
                    int box = box_index(row, col);
                    if ((col_mask[col] & bit) || (box_mask[box] & bit))
                        continue;
                    found_pos = pos;
                    ++count;
                    if (count > 1)
                        break;
                }
                if (count == 0)
                    return 0;
                if (count == 1 && grid[found_pos] == 0) {
                    int pos = found_pos;
                    int col = pos % SUDOKU_N;
                    int box = box_index(row, col);
                    grid[pos] = (unsigned char)value;
                    row_mask[row] |= bit;
                    col_mask[col] |= bit;
                    box_mask[box] |= bit;
                    changed = 1;
                }
            }
        }

        /* Hidden singles em colunas. */
        for (int col = 0; col < SUDOKU_N; ++col) {
            for (int value = 1; value <= SUDOKU_N; ++value) {
                uint32_t bit = 1u << value;
                if (col_mask[col] & bit)
                    continue;
                int found_pos = -1;
                int count = 0;
                for (int row = 0; row < SUDOKU_N; ++row) {
                    int pos = row * SUDOKU_N + col;
                    if (grid[pos] != 0)
                        continue;
                    int box = box_index(row, col);
                    if ((row_mask[row] & bit) || (box_mask[box] & bit))
                        continue;
                    found_pos = pos;
                    ++count;
                    if (count > 1)
                        break;
                }
                if (count == 0)
                    return 0;
                if (count == 1 && grid[found_pos] == 0) {
                    int pos = found_pos;
                    int row = pos / SUDOKU_N;
                    int box = box_index(row, col);
                    grid[pos] = (unsigned char)value;
                    row_mask[row] |= bit;
                    col_mask[col] |= bit;
                    box_mask[box] |= bit;
                    changed = 1;
                }
            }
        }

        /* Hidden singles em blocos. */
        for (int box = 0; box < SUDOKU_N; ++box) {
            int brow = (box / BOX_SIZE) * BOX_SIZE;
            int bcol = (box % BOX_SIZE) * BOX_SIZE;
            for (int value = 1; value <= SUDOKU_N; ++value) {
                uint32_t bit = 1u << value;
                if (box_mask[box] & bit)
                    continue;
                int found_pos = -1;
                int count = 0;
                for (int dr = 0; dr < BOX_SIZE && count <= 1; ++dr) {
                    for (int dc = 0; dc < BOX_SIZE; ++dc) {
                        int row = brow + dr;
                        int col = bcol + dc;
                        int pos = row * SUDOKU_N + col;
                        if (grid[pos] != 0)
                            continue;
                        if ((row_mask[row] & bit) || (col_mask[col] & bit))
                            continue;
                        found_pos = pos;
                        ++count;
                        if (count > 1)
                            break;
                    }
                }
                if (count == 0)
                    return 0;
                if (count == 1 && grid[found_pos] == 0) {
                    int pos = found_pos;
                    int row = pos / SUDOKU_N;
                    int col = pos % SUDOKU_N;
                    grid[pos] = (unsigned char)value;
                    row_mask[row] |= bit;
                    col_mask[col] |= bit;
                    box_mask[box] |= bit;
                    changed = 1;
                }
            }
        }
    }

    return 1;
}

/* Cria as possibilidades respeitando as pistas iniciais e executa Algorithm X.
 * Pistas (givens) e singles propagados sao pre-selecionados: suas linhas sao
 * cobertas antes da busca, reduzindo a profundidade e o espaco explorado. */
static void solve_one_puzzle(Puzzle *puzzle, Dlx *dlx)
{
    uint32_t row_mask[MAX_N] = {0};
    uint32_t col_mask[MAX_N] = {0};
    uint32_t box_mask[MAX_N] = {0};
    uint16_t given_node[MAX_CELLS];
    unsigned char grid[MAX_CELLS];
    int given_count = 0;

    memcpy(grid, puzzle->input, (size_t)CELL_COUNT);

    for (int pos = 0; pos < CELL_COUNT; ++pos) {
        given_node[pos] = 0;
        int value = grid[pos];
        if (value == 0)
            continue;
        if (value < 1 || value > SUDOKU_N) {
            puzzle->status = PUZZLE_INVALID;
            return;
        }

        int row = pos / SUDOKU_N;
        int col = pos % SUDOKU_N;
        int box = box_index(row, col);
        uint32_t bit = 1u << value;

        if ((row_mask[row] & bit) || (col_mask[col] & bit) ||
            (box_mask[box] & bit)) {
            puzzle->status = PUZZLE_INVALID;
            return;
        }

        row_mask[row] |= bit;
        col_mask[col] |= bit;
        box_mask[box] |= bit;
    }

    /* Propaga singles antes de montar o DLX (grande ganho no 25x25). */
    if (!propagate_singles(grid, row_mask, col_mask, box_mask)) {
        puzzle->status = PUZZLE_UNSOLVABLE;
        return;
    }

    dlx_initialize(dlx);

    for (int pos = 0; pos < CELL_COUNT; ++pos) {
        int row = pos / SUDOKU_N;
        int col = pos % SUDOKU_N;
        int box = box_index(row, col);
        uint32_t candidates;

        if (grid[pos] != 0) {
            candidates = 1u << grid[pos];
        } else {
            uint32_t used = row_mask[row] | col_mask[col] | box_mask[box];
            candidates = FULL_MASK & ~used;
        }

        if (candidates == 0) {
            puzzle->status = PUZZLE_UNSOLVABLE;
            return;
        }

        while (candidates != 0) {
            uint32_t bit = candidates & (0u - candidates);
            candidates &= candidates - 1u;
            int value = __builtin_ctz(bit);

            uint16_t node = dlx_add_candidate(dlx, pos, value);
            if (node == 0) {
                puzzle->status = PUZZLE_MEMORY_ERROR;
                return;
            }
            if (grid[pos] != 0)
                given_node[pos] = node;
        }
    }

    /* Pre-seleciona pistas/singles propagados: cobre colunas antes da busca. */
    for (int pos = 0; pos < CELL_COUNT; ++pos) {
        uint16_t node = given_node[pos];
        if (node == 0)
            continue;
        /* Se alguma coluna da pista ja foi coberta, o tabuleiro e inconsistente. */
        if (dlx->column_size[dlx->column[node]] == 0) {
            puzzle->status = PUZZLE_INVALID;
            return;
        }
        for (uint16_t j = dlx->right[node]; j != node; j = dlx->right[j]) {
            if (dlx->column_size[dlx->column[j]] == 0) {
                puzzle->status = PUZZLE_INVALID;
                return;
            }
        }
        /* Cobre a coluna da celula (como dlx_search faz) e seleciona a linha. */
        dlx_cover(dlx, dlx->column[node]);
        dlx_select_row(dlx, node, (uint16_t)given_count++);
    }

    if (!dlx_search(dlx, (uint16_t)given_count)) {
        puzzle->status = PUZZLE_UNSOLVABLE;
        return;
    }

    memset(puzzle->solution, 0, (size_t)CELL_COUNT);
    for (int i = 0; i < (int)dlx->solution_depth; ++i) {
        uint16_t candidate_id = dlx->selected_rows[i];
        int pos = dlx->candidate_pos[candidate_id];
        puzzle->solution[pos] = dlx->candidate_value[candidate_id];
    }

    puzzle->status = PUZZLE_SOLVED;
}

static size_t remove_line_ending(char *line)
{
    line[strcspn(line, "\r\n")] = '\0';
    return strlen(line);
}

static int parse_csv_line(char *line,
                          unsigned char input[MAX_CELLS],
                          unsigned char expected[MAX_CELLS])
{
    size_t length = remove_line_ending(line);
    char *comma = strchr(line, ',');

    if (comma == NULL || strchr(comma + 1, ',') != NULL)
        return 0;

    size_t puzzle_length = (size_t)(comma - line);
    if (puzzle_length + 1u > length)
        return 0;
    size_t solution_length = length - puzzle_length - 1u;

    if (puzzle_length != (size_t)CELL_COUNT ||
        solution_length != (size_t)CELL_COUNT)
        return 0;

    for (int i = 0; i < CELL_COUNT; ++i) {
        int puzzle_value = symbol_to_number(line[i]);
        int solution_value = symbol_to_number(comma[1 + i]);

        if (puzzle_value < 0 || solution_value < 1 ||
            solution_value > SUDOKU_N)
            return 0;
        if (puzzle_value != 0 && puzzle_value != solution_value)
            return 0;

        input[i] = (unsigned char)puzzle_value;
        expected[i] = (unsigned char)solution_value;
    }

    return 1;
}

static int read_puzzles(const char *path, size_t requested_count,
                        Puzzle **puzzles_out, size_t *count_out)
{
    FILE *file = fopen(path, "r");
    if (file == NULL) {
        perror("Erro ao abrir o arquivo de entrada");
        return 0;
    }

    char *line = NULL;
    size_t line_capacity = 0;
    ssize_t line_length = getline(&line, &line_capacity, file);

    if (line_length == -1) {
        fprintf(stderr, "Erro: arquivo CSV vazio.\n");
        free(line);
        fclose(file);
        return 0;
    }

    remove_line_ending(line);
    if (strcmp(line, "puzzle,solution") != 0) {
        fprintf(stderr, "Erro: cabecalho esperado: puzzle,solution\n");
        free(line);
        fclose(file);
        return 0;
    }

    Puzzle *puzzles = calloc(requested_count, sizeof(*puzzles));
    if (puzzles == NULL) {
        fprintf(stderr, "Erro: memoria insuficiente para armazenar os Sudokus.\n");
        free(line);
        fclose(file);
        return 0;
    }

    size_t count = 0;
    int ok = 1;
    int dimensions_configured = 0;

    while (count < requested_count &&
           (line_length = getline(&line, &line_capacity, file)) != -1) {
        (void)line_length;
        if (line[0] == '\n' || line[0] == '\r' || line[0] == '\0')
            continue;

        if (!dimensions_configured) {
            char *comma = strchr(line, ',');
            if (comma == NULL) {
                fprintf(stderr, "Erro: primeira linha de dados invalida.\n");
                ok = 0;
                break;
            }
            if (!configure_dimensions((size_t)(comma - line))) {
                ok = 0;
                break;
            }
            dimensions_configured = 1;
        }

        if (!parse_csv_line(line, puzzles[count].input,
                            puzzles[count].expected)) {
            fprintf(stderr, "Erro: registro %zu possui formato invalido.\n",
                    count + 1);
            ok = 0;
            break;
        }

        puzzles[count].status = PUZZLE_PENDING;
        ++count;
    }

    if (ok && !dimensions_configured) {
        fprintf(stderr, "Erro: o CSV nao possui Sudokus.\n");
        ok = 0;
    }
    if (ok && ferror(file)) {
        perror("Erro durante a leitura do CSV");
        ok = 0;
    }
    if (ok && count < requested_count) {
        fprintf(stderr,
                "Erro: solicitados %zu Sudokus, mas encontrados %zu.\n",
                requested_count, count);
        ok = 0;
    }

    free(line);
    fclose(file);

    if (!ok) {
        free(puzzles);
        return 0;
    }

    *puzzles_out = puzzles;
    *count_out = count;
    return 1;
}

static int write_solutions(const char *path, const Puzzle *puzzles,
                           size_t count)
{
    FILE *file = fopen(path, "w");
    if (file == NULL) {
        perror("Erro ao abrir o arquivo de saida");
        return 0;
    }

    fprintf(file, "puzzle,solution\n");
    for (size_t i = 0; i < count; ++i) {
        for (int j = 0; j < CELL_COUNT; ++j)
            fputc(number_to_symbol(puzzles[i].input[j]), file);
        fputc(',', file);
        for (int j = 0; j < CELL_COUNT; ++j)
            fputc(number_to_symbol(puzzles[i].solution[j]), file);
        fputc('\n', file);
    }

    int ok = !ferror(file);
    if (fclose(file) != 0)
        ok = 0;
    if (!ok)
        fprintf(stderr, "Erro ao gravar o arquivo de saida.\n");
    return ok;
}

static int parse_positive_size(const char *text, size_t *value_out)
{
    if (text == NULL || text[0] == '\0' || text[0] == '-')
        return 0;

    errno = 0;
    char *end = NULL;
    unsigned long long value = strtoull(text, &end, 10);
    if (end == text || *end != '\0' || errno == ERANGE || value == 0 ||
        value > (unsigned long long)(SIZE_MAX / sizeof(Puzzle)))
        return 0;

    *value_out = (size_t)value;
    return 1;
}

static int parse_positive_int(const char *text, int *value_out)
{
    if (text == NULL || text[0] == '\0' || text[0] == '-')
        return 0;

    errno = 0;
    char *end = NULL;
    long value = strtol(text, &end, 10);
    if (end == text || *end != '\0' || errno == ERANGE ||
        value < 1 || value > INT_MAX)
        return 0;

    *value_out = (int)value;
    return 1;
}

int main(int argc, char **argv)
{
    if (argc != 5) {
        fprintf(stderr,
                "Uso: %s entrada.csv saida.csv quantidade_sudokus threads\n",
                argv[0]);
        return EXIT_FAILURE;
    }

    size_t requested_count;
    int threads;
    if (!parse_positive_size(argv[3], &requested_count)) {
        fprintf(stderr, "Erro: quantidade de Sudokus deve ser positiva.\n");
        return EXIT_FAILURE;
    }
    if (!parse_positive_int(argv[4], &threads)) {
        fprintf(stderr, "Erro: quantidade de threads deve ser positiva.\n");
        return EXIT_FAILURE;
    }

    Puzzle *puzzles = NULL;
    size_t puzzle_count = 0;
    if (!read_puzzles(argv[1], requested_count, &puzzles, &puzzle_count))
        return EXIT_FAILURE;

    printf("Dimensao: %dx%d | blocos: %dx%d\n",
           SUDOKU_N, SUDOKU_N, BOX_SIZE, BOX_SIZE);
    printf("Sudokus: %zu | threads solicitadas: %d\n",
           puzzle_count, threads);
    fflush(stdout);

    omp_set_dynamic(0);
    omp_set_num_threads(threads);

    int allocation_failed = 0;
    double start_time = omp_get_wtime();

    /* Cada thread aloca um workspace DLX e o reutiliza nos seus Sudokus. */
    #pragma omp parallel default(none) shared(puzzles, puzzle_count, allocation_failed)
    {
        Dlx *workspace = malloc(sizeof(*workspace));
        if (workspace == NULL) {
            #pragma omp atomic write
            allocation_failed = 1;
        }

        #pragma omp for schedule(dynamic, 1)
        for (size_t i = 0; i < puzzle_count; ++i) {
            if (workspace != NULL)
                solve_one_puzzle(&puzzles[i], workspace);
            else
                puzzles[i].status = PUZZLE_MEMORY_ERROR;
        }

        free(workspace);
    }

    double elapsed = omp_get_wtime() - start_time;

    size_t correct = 0;
    size_t invalid = 0;
    size_t unsolvable = 0;
    size_t different = 0;
    size_t memory_errors = 0;

    for (size_t i = 0; i < puzzle_count; ++i) {
        if (puzzles[i].status == PUZZLE_SOLVED) {
            if (memcmp(puzzles[i].solution, puzzles[i].expected,
                       (size_t)CELL_COUNT) == 0) {
                ++correct;
            } else {
                puzzles[i].status = PUZZLE_INCORRECT;
                ++different;
                fprintf(stderr,
                        "Sudoku %zu: solucao encontrada difere do gabarito.\n",
                        i + 1);
            }
        } else if (puzzles[i].status == PUZZLE_INVALID) {
            ++invalid;
            fprintf(stderr, "Sudoku %zu: pistas iniciais inconsistentes.\n", i + 1);
        } else if (puzzles[i].status == PUZZLE_MEMORY_ERROR) {
            ++memory_errors;
        } else {
            ++unsolvable;
            fprintf(stderr, "Sudoku %zu: nenhuma solucao encontrada.\n", i + 1);
        }
    }

    printf("Sudokus resolvidos corretamente: %zu/%zu\n", correct, puzzle_count);
    printf("Tempo de resolucao: %.6f segundos\n", elapsed);
    printf("Threads solicitadas: %d\n", threads);

    if (allocation_failed || correct != puzzle_count) {
        fprintf(stderr,
                "Falha: invalidos=%zu, sem solucao=%zu, divergentes=%zu, "
                "erro_memoria=%zu.\n",
                invalid, unsolvable, different, memory_errors);
        fprintf(stderr, "Arquivo de saida nao foi gerado.\n");
        free(puzzles);
        return EXIT_FAILURE;
    }

    if (!write_solutions(argv[2], puzzles, puzzle_count)) {
        free(puzzles);
        return EXIT_FAILURE;
    }

    printf("Resultados gravados em: %s\n", argv[2]);
    free(puzzles);
    return EXIT_SUCCESS;
}
