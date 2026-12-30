/* Conditions joined by AND, OR and NOT at random, and what they say about a row. Needs below(). */
#include "internal.h"

/* An operation for the `depth` conditions before it. */
static brw_pred random_join(int depth)
{
    int op = BRW_OP_AND + (int)below(3);
    int n = op == BRW_OP_NOT ? 1 : below(10) == 0 ? 0 : 1 + (int)below((size_t)depth);
    return (brw_pred){ .op = op, .nvals = n };
}

/* In SQL a condition is false, unknown or true: 0, 1 or 2. Apply `p` to the last of the `depth`
 * values. Returns how many there are then. */
static int join_values(const brw_pred *p, int *value, int depth)
{
    if (p->op == BRW_OP_NOT) { value[depth - 1] = 2 - value[depth - 1]; return depth; }
    int all = 2, any = 0;
    for (int i = 0; i < p->nvals; i++) {
        int v = value[--depth];
        if (v < all) all = v;
        if (v > any) any = v;
    }
    value[depth] = p->op == BRW_OP_AND ? all : any;
    return depth + 1;
}
