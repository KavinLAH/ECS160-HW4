// Grammar-aware AST mutator for arith (ECS 160 HW4 - Part C)
// Parses input into a binary expression tree, mutates it, and serializes back.
// macOS: clang -O2 -fPIC -shared -I/path/to/AFLplusplus/include
// custom_mutator.c -o custom_mutator.dylib Linux: gcc -O2 -fPIC -shared
// -I/path/to/AFLplusplus/include custom_mutator.c -o custom_mutator.so
#include "afl-fuzz.h"

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_NODES 1024
#define MAX_PARSE_DEPTH 256
#define OUT_BUF_CAP 65536

typedef enum { NODE_NUM = 0, NODE_BINOP } node_type_t;

typedef struct ast_node {
  node_type_t type;
  char num_str[64];
  char op;
  struct ast_node *left;
  struct ast_node *right;
} ast_node_t;

typedef struct {
  afl_state_t *afl;
  unsigned int rng_state;
  uint8_t *out_buf;
  size_t out_cap;
} mutator_state_t;

static const char OPS[] = {'+', '-', '*', '/', '^'};

static const char *INTERESTING_NUMS[] = {"0",
                                         "-0",
                                         "1",
                                         "-1",
                                         "2",
                                         "-2",
                                         "10",
                                         "64",
                                         "65",
                                         "100",
                                         "1e9",
                                         "1000000000",
                                         "-1000000000",
                                         "2147483647",
                                         "-2147483648",
                                         "9223372036854775807",
                                         "-9223372036854775808",
                                         "1e308",
                                         "-1e308",
                                         "1e-308",
                                         "0.5",
                                         "-0.5",
                                         "3.14159",
                                         "inf",
                                         "-inf",
                                         "nan",
                                         "0x10"};

static unsigned int fast_rand(mutator_state_t *st) {
  st->rng_state = st->rng_state * 1664525u + 1013904223u;
  return st->rng_state;
}

static size_t rand_range(mutator_state_t *st, size_t n) {
  return n == 0 ? 0 : (size_t)(fast_rand(st) % n);
}

static ast_node_t *new_num_node(const char *s) {
  ast_node_t *n = calloc(1, sizeof(ast_node_t));
  if (!n)
    return NULL;
  n->type = NODE_NUM;
  snprintf(n->num_str, sizeof(n->num_str), "%s", s);
  return n;
}

static ast_node_t *new_binop_node(char op, ast_node_t *l, ast_node_t *r) {
  ast_node_t *n = calloc(1, sizeof(ast_node_t));
  if (!n)
    return NULL;
  n->type = NODE_BINOP;
  n->op = op;
  n->left = l;
  n->right = r;
  return n;
}

static void free_ast(ast_node_t *n) {
  if (!n)
    return;
  if (n->type == NODE_BINOP) {
    free_ast(n->left);
    free_ast(n->right);
  }
  free(n);
}

static ast_node_t *clone_ast(const ast_node_t *n) {
  if (!n)
    return NULL;
  if (n->type == NODE_NUM)
    return new_num_node(n->num_str);
  return new_binop_node(n->op, clone_ast(n->left), clone_ast(n->right));
}

static void skip_ws(const char **p, const char *end) {
  while (*p < end && isspace((unsigned char)**p)) {
    (*p)++;
  }
}

static int is_op(char c) {
  return c == '+' || c == '-' || c == '*' || c == '/' || c == '^';
}

// Parse a number token or parenthesized binary expression.
static ast_node_t *parse_expr(const char **p, const char *end, int depth) {
  if (depth > MAX_PARSE_DEPTH)
    return NULL;
  skip_ws(p, end);
  if (*p >= end)
    return NULL;

  if (**p != '(') {
    const char *start = *p;
    if (**p == '+' || **p == '-')
      (*p)++;
    while (*p < end) {
      char c = **p;
      if (isspace((unsigned char)c) || c == '(' || c == ')')
        break;
      if (is_op(c)) {
        // Allow +/- right after exponent 'e'/'E'/'p'/'P' (e.g. 1e-5)
        if ((c == '+' || c == '-') && *p > start &&
            ((*p)[-1] == 'e' || (*p)[-1] == 'E' || (*p)[-1] == 'p' ||
             (*p)[-1] == 'P')) {
          (*p)++;
          continue;
        }
        break;
      }
      (*p)++;
    }
    size_t len = (size_t)(*p - start);
    if (len == 0 || len >= sizeof(((ast_node_t *)0)->num_str))
      return NULL;
    char buf[64];
    memcpy(buf, start, len);
    buf[len] = '\0';
    return new_num_node(buf);
  }

  (*p)++; // consume '('
  ast_node_t *left = parse_expr(p, end, depth + 1);
  if (!left)
    return NULL;

  skip_ws(p, end);
  if (*p >= end || !is_op(**p)) {
    free_ast(left);
    return NULL;
  }
  char op = **p;
  (*p)++;

  ast_node_t *right = parse_expr(p, end, depth + 1);
  if (!right) {
    free_ast(left);
    return NULL;
  }

  skip_ws(p, end);
  if (*p >= end || **p != ')') {
    free_ast(left);
    free_ast(right);
    return NULL;
  }
  (*p)++; // consume ')'

  return new_binop_node(op, left, right);
}

static ast_node_t *parse_buffer(const uint8_t *buf, size_t len) {
  const char *p = (const char *)buf;
  const char *end = p + len;
  return parse_expr(&p, end, 0);
}

static const char *pick_random_num_str(mutator_state_t *st, char *tmp,
                                       size_t tmp_sz) {
  if (rand_range(st, 3) != 0) {
    size_t count = sizeof(INTERESTING_NUMS) / sizeof(INTERESTING_NUMS[0]);
    return INTERESTING_NUMS[rand_range(st, count)];
  }
  int v = (int)(fast_rand(st) % 2001) - 1000;
  snprintf(tmp, tmp_sz, "%d", v);
  return tmp;
}

static ast_node_t *gen_random_ast(mutator_state_t *st, int depth) {
  if (depth <= 0 || rand_range(st, 3) == 0) {
    char tmp[32];
    return new_num_node(pick_random_num_str(st, tmp, sizeof(tmp)));
  }
  char op = OPS[rand_range(st, sizeof(OPS))];
  return new_binop_node(op, gen_random_ast(st, depth - 1),
                        gen_random_ast(st, depth - 1));
}

static void collect_nodes(ast_node_t *n, ast_node_t **arr, size_t *count) {
  if (!n || *count >= MAX_NODES)
    return;
  arr[(*count)++] = n;
  if (n->type == NODE_BINOP) {
    collect_nodes(n->left, arr, count);
    collect_nodes(n->right, arr, count);
  }
}

static void mutate_ast(mutator_state_t *st, ast_node_t **root,
                       const ast_node_t *add_root) {
  ast_node_t *nodes[MAX_NODES];
  size_t count = 0;
  collect_nodes(*root, nodes, &count);
  if (count == 0)
    return;

  ast_node_t *target = nodes[rand_range(st, count)];
  size_t choice = rand_range(st, 6);

  if (choice == 0 && target->type == NODE_BINOP) {
    // Mutate operator
    target->op = OPS[rand_range(st, sizeof(OPS))];
  } else if (choice == 1 && target->type == NODE_BINOP) {
    // Swap left and right subtrees
    ast_node_t *tmp = target->left;
    target->left = target->right;
    target->right = tmp;
  } else if (choice == 2 && target->type == NODE_NUM) {
    // Replace number with an interesting or random value
    char tmp[32];
    snprintf(target->num_str, sizeof(target->num_str), "%s",
             pick_random_num_str(st, tmp, sizeof(tmp)));
  } else if (choice == 3) {
    // Wrap target in a new binary expression to grow depth/steps
    char tmp[32];
    ast_node_t *leaf = new_num_node(pick_random_num_str(st, tmp, sizeof(tmp)));
    ast_node_t *copy = clone_ast(target);
    if (leaf && copy) {
      char op = OPS[rand_range(st, sizeof(OPS))];
      if (target->type == NODE_BINOP) {
        free_ast(target->left);
        free_ast(target->right);
      }
      target->type = NODE_BINOP;
      target->op = op;
      if (rand_range(st, 2) == 0) {
        target->left = copy;
        target->right = leaf;
      } else {
        target->left = leaf;
        target->right = copy;
      }
    } else {
      free_ast(leaf);
      free_ast(copy);
    }
  } else if (choice == 4 && target->type == NODE_BINOP) {
    // Collapse binary node to one of its children
    ast_node_t *kept = rand_range(st, 2) == 0 ? target->left : target->right;
    ast_node_t *drop = (kept == target->left) ? target->right : target->left;
    free_ast(drop);
    ast_node_t saved = *kept;
    free(kept);
    *target = saved;
  } else if (add_root != NULL) {
    // Crossover: splice a subtree from add_root into target
    ast_node_t *add_nodes[MAX_NODES];
    size_t add_count = 0;
    collect_nodes((ast_node_t *)add_root, add_nodes, &add_count);
    if (add_count > 0) {
      ast_node_t *donor = clone_ast(add_nodes[rand_range(st, add_count)]);
      if (donor) {
        if (target->type == NODE_BINOP) {
          free_ast(target->left);
          free_ast(target->right);
        }
        *target = *donor;
        free(donor);
      }
    }
  } else {
    // Fallback: mutate root or generate a new expression
    char tmp[32];
    if (target->type == NODE_NUM) {
      snprintf(target->num_str, sizeof(target->num_str), "%s",
               pick_random_num_str(st, tmp, sizeof(tmp)));
    } else {
      target->op = OPS[rand_range(st, sizeof(OPS))];
    }
  }
}

static size_t serialize_ast(const ast_node_t *n, char *buf, size_t pos,
                            size_t cap) {
  if (!n || pos >= cap)
    return pos;
  if (n->type == NODE_NUM) {
    size_t len = strlen(n->num_str);
    if (pos + len > cap)
      return pos;
    memcpy(buf + pos, n->num_str, len);
    return pos + len;
  }
  if (pos + 1 > cap)
    return pos;
  buf[pos++] = '(';
  pos = serialize_ast(n->left, buf, pos, cap);
  if (pos + 1 > cap)
    return pos;
  buf[pos++] = n->op;
  pos = serialize_ast(n->right, buf, pos, cap);
  if (pos + 1 > cap)
    return pos;
  buf[pos++] = ')';
  return pos;
}

void *afl_custom_init(afl_state_t *afl, unsigned int seed) {
  mutator_state_t *st = calloc(1, sizeof(mutator_state_t));
  if (!st)
    return NULL;
  st->afl = afl;
  st->rng_state = seed ? seed : 1;
  st->out_cap = OUT_BUF_CAP;
  st->out_buf = malloc(st->out_cap);
  if (!st->out_buf) {
    free(st);
    return NULL;
  }
  return st;
}

// Main fuzzing entry point called by AFL++ on every mutation
size_t afl_custom_fuzz(void *data, uint8_t *buf, size_t buf_size,
                       uint8_t **out_buf, uint8_t *add_buf, size_t add_buf_size,
                       size_t max_size) {
  mutator_state_t *st = (mutator_state_t *)data;
  ast_node_t *root = parse_buffer(buf, buf_size);
  // If AFL++ gave us a broken/unparseable input, start from a fresh valid AST
  if (!root) {
    root = gen_random_ast(st, (int)rand_range(st, 5) + 1);
  }

  ast_node_t *add_root = NULL;
  if (add_buf && add_buf_size > 0) {
    add_root = parse_buffer(add_buf, add_buf_size);
  }

  size_t num_mutations = rand_range(st, 3) + 1;
  for (size_t i = 0; i < num_mutations; i++) {
    mutate_ast(st, &root, add_root);
  }

  size_t cap = max_size < st->out_cap ? max_size : st->out_cap;
  size_t out_len = serialize_ast(root, (char *)st->out_buf, 0, cap);

  free_ast(root);
  free_ast(add_root);

  if (out_len == 0 && cap >= 1) {
    st->out_buf[0] = '0';
    out_len = 1;
  }
  *out_buf = st->out_buf;
  return out_len;
}

void afl_custom_deinit(void *data) {
  mutator_state_t *st = (mutator_state_t *)data;
  if (!st)
    return;
  free(st->out_buf);
  free(st);
}
