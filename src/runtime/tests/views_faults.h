#ifndef EBI_VIEWS_FAULTS_H
#define EBI_VIEWS_FAULTS_H

#include "ebi_views.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Fault library only. Fail the next collection after staging n live objects. */
int32_t ebi_rt_test_view_fail_move(ebi_rt_context* ctx, uint64_t n);

#ifdef __cplusplus
}
#endif
#endif
