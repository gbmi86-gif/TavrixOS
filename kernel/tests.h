/* kernel/tests.h - self test phases */
#ifndef TAVRIX_TESTS_H
#define TAVRIX_TESTS_H

void tests_run_pre_sched(void);   /* synchronous tests (boot context)  */
void tests_launch(void);          /* create scheduler test threads     */
void tests_finish(void);          /* poll, evaluate, print verdict     */

#endif /* TAVRIX_TESTS_H */

void tests_results(int *pass, int *fail, int *skip); /* totals incl. skip */
