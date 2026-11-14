/* In-place sorting without qsort() (MISRA C:2012 Rule 21.9). */
#ifndef ECU_SORT_H
#define ECU_SORT_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Same contract as the qsort() comparison function. */
typedef int (*ecu_cmp_fn)(const void *a, const void *b);

/* Heapsort: O(n log n), no allocation, not stable (like qsort()). */
void ecu_sort(void *base, size_t n, size_t size, ecu_cmp_fn cmp);

#ifdef __cplusplus
}
#endif

#endif /* ECU_SORT_H */
