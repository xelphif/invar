/*
 * Minimal BST example for invar.
 */

#include "invar.h"
#include <stdlib.h>

struct node {
  int          k;
  struct node *l, *r;
};

struct bst {
  struct node *root;
};

static struct node *init(int k) {
  struct node *n = malloc(sizeof(struct node));
  n->k           = k;
  n->l           = NULL;
  n->r           = NULL;
  return n;
}

static struct node *insert(struct node *t, int k) {
  if (t == NULL) return init(k);
  if (k < t->k) t->l = insert(t->l, k);
  if (k > t->k) t->r = insert(t->r, k);

  return t;
}

static struct node *find(struct node *t, int k) {
  if (t == NULL) return NULL;
  if (k < t->k) return find(t->l, k);
  if (k > t->k) return find(t->r, k);

  return t;
}

static struct node *delete(struct node *t, int k) {
  if (t == NULL) return NULL;

  if (k < t->k) {
    t->l = delete(t->l, k);
    return t;
  }
  if (k > t->k) {
    t->r = delete(t->r, k);
    return t;
  }

  if (t->l && t->r) {
    struct node *n = t->r;
    while (n->l)
      n = n->l;

    t->k = n->k;
#ifndef BST_NODEL
    t->r = delete(t->r, n->k);
#endif

    return t;
  } else {
    struct node *n = t->l ? t->l : t->r;
    free(t);
    return n;
  }
}

static size_t treesize(struct node *t) {
  if (t == NULL) return 0;
  return treesize(t->l) + treesize(t->r) + 1;
}

static int *to_array_impl(struct node *t, int *A) {
  if (t == NULL) return A;

  A = to_array_impl(t->l, A);

  *A = t->k;

  return to_array_impl(t->r, A + 1);
}

static size_t to_array(struct node *t, int *A) {
  return to_array_impl(t, A) - A;
}

static void nfree(void *ptr) {
  struct node *t = ptr;

  if (t == NULL) return;

  nfree(t->l);
  nfree(t->r);

  free(t);
}

static void tfree(void *ptr) {
  struct bst *t = ptr;

  nfree(t->root);

  free(t);
}

/*
 * Generators
 */

/* Construct a binary search tree, returning a handler. */
INVAR_GENERATOR(struct bst *, genbst) {
  struct bst *tree = malloc(sizeof(struct bst));
  tree->root       = NULL;

  invar_defer(ctx, tfree, tree);

  for (size_t i = 0; invar_draw_more(ctx, i, 30); i++)
    tree->root = insert(tree->root, invar_draw_range(ctx, 0, 20));

  return tree;
}

#define MAX_OPS 100

struct operation {
  enum { INSERT, DELETE } op;
  int k;
};

/* Draw a single operation and the key it applies to. */
INVAR_GENERATOR(struct operation, genop) {
  struct operation o;
  o.op = invar_draw_bool(ctx) ? DELETE : INSERT;
  o.k  = invar_draw_range(ctx, 0, 20);

  return o;
}

/* Apply an operation to the tree, returning its new root. */
static struct node *apply(struct invar_context *ctx, struct node *t,
                          struct operation o) {
  invar_note(ctx, "%s %d", o.op == INSERT ? "insert" : "delete", o.k);
  return o.op == INSERT ? insert(t, o.k) : delete(t, o.k);
}

/*
 * Properties
 */

/* Ensure that an insert operation does not violate the BST's invariant
 * ordering. */
INVAR_PROPERTY(insert_valid) {
  struct bst *t = genbst(ctx);

  int    buf[21];
  size_t len = to_array(t->root, buf);

  for (size_t i = 1; i < len; i++)
    if (buf[i - 1] >= buf[i]) return false;

  return true;
}

INVAR_PROPERTY(insert_find) {
  struct bst *t = genbst(ctx);

  int k   = invar_draw_range(ctx, 0, 20);
  t->root = insert(t->root, k);

  struct node *n = find(t->root, k);

  return n && k == n->k;
}

/* Ensure the tree remains the same size after two consecutive insert operations
 * using the same key. */
INVAR_PROPERTY(insert_idempotent) {
  struct bst *t = genbst(ctx);

  int k   = invar_draw_range(ctx, 0, 20);
  t->root = insert(t->root, k);

  size_t size = treesize(t->root);
  t->root     = insert(t->root, k);

  return size == treesize(t->root);
}

/* Delete a node from the tree and ensure that find returns NULL. */
INVAR_PROPERTY(delete_find) {
  struct bst *t = genbst(ctx);

  int k = invar_draw_range(ctx, 0, 20);

  t->root = delete(t->root, k);

  return !find(t->root, k);
}

/* Ensure that the BST invariably stays in order after a chain of insert and
 * delete operations. */
INVAR_PROPERTY(ops_valid) {
  struct bst *t = malloc(sizeof(struct bst));
  t->root       = NULL;
  invar_defer(ctx, tfree, t);

  for (size_t i = 0; invar_draw_more(ctx, i, MAX_OPS); i++)
    t->root = apply(ctx, t->root, genop(ctx));

  int    A[21];
  size_t len = to_array(t->root, A);

  for (size_t i = 1; i < len; i++)
    if (A[i - 1] >= A[i]) return false;

  return true;
}

/* Construct a model of values that should be present in the BST. Then, using
 * the resulting model, construct and expected array, which we then compare to
 * the actual array produced by the BST. */
INVAR_PROPERTY(model_valid) {
  struct bst *t = malloc(sizeof(struct bst));
  t->root       = NULL;
  invar_defer(ctx, tfree, t);

  bool model[21] = {0};

  for (size_t i = 0; invar_draw_more(ctx, i, MAX_OPS); i++) {
    struct operation o = genop(ctx);
    t->root            = apply(ctx, t->root, o);
    model[o.k]         = o.op == INSERT;
  }

  size_t mcount = 0;
  for (int i = 0; i < 21; i++)
    mcount += model[i];

  int    A[21] = {0};
  size_t len   = to_array(t->root, A);

  if (mcount != len) return false;

  int E[21] = {0};

  for (size_t i = 0, j = 0; i < 21; i++)
    if (model[i]) E[j++] = i;

  for (size_t i = 0; i < len; i++)
    if (E[i] != A[i]) return false;

  return true;
}

struct invar_property props[] = {
    INVAR_PROP(insert_valid),
    INVAR_PROP(insert_find),
    INVAR_PROP(insert_idempotent),
    INVAR_PROP(delete_find),
    INVAR_PROP(ops_valid),
    INVAR_PROP(model_valid),
    {0},
};

struct invar_specification spec = {
    .name  = "bst",
    .props = props,
};

INVAR_VERIFY(&spec)
