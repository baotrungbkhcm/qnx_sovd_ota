#include "ecu_sort.h"

static void swap_elems(unsigned char *b, size_t i, size_t j, size_t size) {
    unsigned char *x = &b[i * size];
    unsigned char *y = &b[j * size];
    size_t k;

    for (k = 0u; k < size; k++) {
        unsigned char t = x[k];

        x[k] = y[k];
        y[k] = t;
    }
}

/* Restores the max-heap property of b[0..n) below root. */
static void sift_down(unsigned char *b, size_t root, size_t n, size_t size,
                      ecu_cmp_fn cmp) {
    size_t r = root;
    size_t child = (2u * r) + 1u;

    while (child < n) {
        size_t big = child;

        if ((child + 1u) < n) {
            if (cmp(&b[child * size], &b[(child + 1u) * size]) < 0) {
                big = child + 1u;
            }
        }
        if (cmp(&b[r * size], &b[big * size]) >= 0) {
            child = n;
        } else {
            swap_elems(b, r, big, size);
            r = big;
            child = (2u * r) + 1u;
        }
    }
}

void ecu_sort(void *base, size_t n, size_t size, ecu_cmp_fn cmp) {
    unsigned char *b = (unsigned char *)base;
    size_t i;
    size_t end;

    if ((b != NULL) && (cmp != NULL) && (n > 1u) && (size > 0u)) {
        for (i = n / 2u; i > 0u; i--) {
            sift_down(b, i - 1u, n, size, cmp);
        }
        for (end = n - 1u; end > 0u; end--) {
            swap_elems(b, 0u, end, size);
            sift_down(b, 0u, end, size, cmp);
        }
    }
}
