/* cases.c - bugs and fixes from OSTEP chapters 26 to 32, as runnable programs.
 *
 * Try this first: read a case, decide whether it is broken and in which
 * order it breaks, and only then run   ./run.sh 3 <name>
 */
#include <stddef.h>
#include "mv.h"

/* ---------- ch 26: two threads, one counter ------------------------------ */

static mv_int counter;
static mv_mutex m;

static void add_one(void *arg) { (void)arg;
    int v = mv_load(&counter);       /* mov  counter, %eax */
    mv_store(&counter, v + 1);       /* mov  %eax+1, counter */
}
static void counter_race(void *arg) { (void)arg;
    mv_int_init(&counter, "counter", 0);
    int a = mv_spawn(add_one, NULL, "A"), b = mv_spawn(add_one, NULL, "B");
    mv_join(a); mv_join(b);
    int v = mv_load(&counter);
    mv_outcome(v);
    mv_check(v == 2, "two threads added 1, but the counter is not 2");
}

static void add_one_locked(void *arg) { (void)arg;
    mv_lock(&m);
    mv_store(&counter, mv_load(&counter) + 1);
    mv_unlock(&m);
}
static void counter_locked(void *arg) { (void)arg;
    mv_int_init(&counter, "counter", 0); mv_mutex_init(&m, "m");
    int a = mv_spawn(add_one_locked, NULL, "A"), b = mv_spawn(add_one_locked, NULL, "B");
    mv_join(a); mv_join(b);
    int v = mv_load(&counter);
    mv_outcome(v);
    mv_check(v == 2, "two threads added 1, but the counter is not 2");
}

/* ---------- ch 28: building a lock --------------------------------------- */

static mv_int flag, inside, turn, want[2], next_ticket, now_serving;

/* Every lock below is judged by the same question: were two threads ever in
 * the critical section at once? `inside` counts them. */
static void critical_section(void) {
    int others = mv_add(&inside, 1);
    mv_check(others == 0, "two threads are inside the critical section");
    mv_add(&inside, -1);
}

/* Figure 28.1: test, then set. The gap between the two is the bug. */
static void use_flag_lock(void *arg) { (void)arg;
    while (mv_aload(&flag) == 1) mv_pause();
    mv_astore(&flag, 1);
    critical_section();
    mv_astore(&flag, 0);
}
static void flag_lock(void *arg) { (void)arg;
    mv_int_init(&flag, "flag", 0); mv_int_init(&inside, "inside", 0);
    int a = mv_spawn(use_flag_lock, NULL, "A"), b = mv_spawn(use_flag_lock, NULL, "B");
    mv_join(a); mv_join(b);
}

/* Figure 28.3: the hardware does test AND set as one step. */
static void use_swap_lock(void *arg) { (void)arg;
    while (mv_swap(&flag, 1) == 1) mv_pause();
    critical_section();
    mv_astore(&flag, 0);
}
static void swap_lock(void *arg) { (void)arg;
    mv_int_init(&flag, "flag", 0); mv_int_init(&inside, "inside", 0);
    int a = mv_spawn(use_swap_lock, NULL, "A"), b = mv_spawn(use_swap_lock, NULL, "B");
    mv_join(a); mv_join(b);          /* add a third thread and watch the timelines explode */
}

/* Peterson's algorithm: a lock from plain loads and stores. Correct here,
 * because this engine runs one step at a time. A real CPU may reorder the
 * store to want[me] with the load of want[other], and then it breaks. */
static int zero = 0, one = 1;
static void use_peterson(void *arg) {
    int me = *(int *)arg, other = 1 - me;
    mv_astore(&want[me], 1);
    mv_astore(&turn, other);
    while (mv_aload(&want[other]) == 1 && mv_aload(&turn) == other) mv_pause();
    critical_section();
    mv_astore(&want[me], 0);
}
static void peterson(void *arg) { (void)arg;
    mv_int_init(&want[0], "want[A]", 0); mv_int_init(&want[1], "want[B]", 0);
    mv_int_init(&turn, "turn", 0); mv_int_init(&inside, "inside", 0);
    int a = mv_spawn(use_peterson, &zero, "A"), b = mv_spawn(use_peterson, &one, "B");
    mv_join(a); mv_join(b);
}

/* Figure 28.7: take a number, wait until it is called. Nobody starves. */
static void use_ticket_lock(void *arg) { (void)arg;
    int mine = mv_add(&next_ticket, 1);
    while (mv_aload(&now_serving) != mine) mv_pause();
    critical_section();
    mv_add(&now_serving, 1);
}
static void ticket_lock(void *arg) { (void)arg;
    mv_int_init(&next_ticket, "ticket", 0); mv_int_init(&now_serving, "serving", 0);
    mv_int_init(&inside, "inside", 0);
    int a = mv_spawn(use_ticket_lock, NULL, "A"), b = mv_spawn(use_ticket_lock, NULL, "B");
    mv_join(a); mv_join(b);
}

/* ---------- ch 29: a linked list without a lock --------------------------- */

static mv_int head, next_of[3];      /* node numbers instead of pointers; 0 = NULL */
static int node1 = 1, node2 = 2;

static void insert(void *arg) {
    int me = *(int *)arg;
    mv_store(&next_of[me], mv_load(&head));
    mv_store(&head, me);
}
static void insert_cas(void *arg) {  /* the lock-free version: retry until nobody interfered */
    int me = *(int *)arg, old;
    do {
        old = mv_aload(&head);
        mv_store(&next_of[me], old);
    } while (!mv_cas(&head, old, me));
}
static void run_list(void (*how)(void *)) {
    mv_int_init(&head, "head", 0);
    mv_int_init(&next_of[1], "n1.next", 0); mv_int_init(&next_of[2], "n2.next", 0);
    int a = mv_spawn(how, &node1, "A"), b = mv_spawn(how, &node2, "B");
    mv_join(a); mv_join(b);
    int length = 0;
    for (int n = mv_aload(&head); n && length < 3; n = mv_load(&next_of[n])) length++;
    mv_outcome(length);
    mv_check(length == 2, "two nodes were inserted, but the list does not have 2");
}
static void list_race(void *arg) { (void)arg; run_list(insert); }
static void list_cas(void *arg) { (void)arg; run_list(insert_cas); }

/* ---------- ch 30: condition variables ------------------------------------ */

static mv_cond c, not_full, not_empty;
static mv_int done, full;

/* Chapter 30.1: the parent checks, the child signals, the parent sleeps. */
static void child_no_lock(void *arg) { (void)arg;
    mv_astore(&done, 1);
    mv_signal(&c);
}
static void lost_wakeup(void *arg) { (void)arg;
    mv_int_init(&done, "done", 0); mv_mutex_init(&m, "m"); mv_cond_init(&c, "c");
    mv_spawn(child_no_lock, NULL, "child");
    if (mv_aload(&done) == 0) {
        mv_lock(&m); mv_wait(&c, &m); mv_unlock(&m);
    }
}
static void child_with_lock(void *arg) { (void)arg;
    mv_lock(&m);
    mv_store(&done, 1);
    mv_signal(&c);
    mv_unlock(&m);
}
static void wakeup_right(void *arg) { (void)arg;
    mv_int_init(&done, "done", 0); mv_mutex_init(&m, "m"); mv_cond_init(&c, "c");
    mv_spawn(child_with_lock, NULL, "child");
    mv_lock(&m);
    while (mv_load(&done) == 0) mv_wait(&c, &m);
    mv_unlock(&m);
}

/* Producer and consumers around a buffer with room for one item.
 * Figure 30.6 uses `if`, figure 30.8 one condition variable, 30.10 is right. */
static void put_item(void) { mv_check(mv_load(&full) == 0, "put into a full buffer");  mv_store(&full, 1); }
static void get_item(void) { mv_check(mv_load(&full) == 1, "get from an empty buffer"); mv_store(&full, 0); }

static void buffer_setup(void) {
    mv_int_init(&full, "full", 0); mv_mutex_init(&m, "m");
    mv_cond_init(&c, "c"); mv_cond_init(&not_full, "not_full"); mv_cond_init(&not_empty, "not_empty");
}
static void run_buffer(void (*producer)(void *), void (*consumer)(void *)) {
    buffer_setup();
    int p = mv_spawn(producer, NULL, "producer");
    int x = mv_spawn(consumer, NULL, "eater1"), y = mv_spawn(consumer, NULL, "eater2");
    mv_join(p); mv_join(x); mv_join(y);
}

static void producer_if(void *arg) { (void)arg;
    for (int i = 0; i < 2; i++) {
        mv_lock(&m);
        if (mv_load(&full) == 1) mv_wait(&not_full, &m);
        put_item(); mv_signal(&not_empty);
        mv_unlock(&m);
    }
}
static void consumer_if(void *arg) { (void)arg;
    mv_lock(&m);
    if (mv_load(&full) == 0) mv_wait(&not_empty, &m);
    get_item(); mv_signal(&not_full);
    mv_unlock(&m);
}
static void buffer_if(void *arg) { (void)arg; run_buffer(producer_if, consumer_if); }

static void producer_one_cond(void *arg) { (void)arg;
    for (int i = 0; i < 2; i++) {
        mv_lock(&m);
        while (mv_load(&full) == 1) mv_wait(&c, &m);
        put_item(); mv_signal(&c);
        mv_unlock(&m);
    }
}
static void consumer_one_cond(void *arg) { (void)arg;
    mv_lock(&m);
    while (mv_load(&full) == 0) mv_wait(&c, &m);
    get_item(); mv_signal(&c);
    mv_unlock(&m);
}
static void buffer_one_cond(void *arg) { (void)arg; run_buffer(producer_one_cond, consumer_one_cond); }

static void producer_right(void *arg) { (void)arg;
    for (int i = 0; i < 2; i++) {
        mv_lock(&m);
        while (mv_load(&full) == 1) mv_wait(&not_full, &m);
        put_item(); mv_signal(&not_empty);
        mv_unlock(&m);
    }
}
static void consumer_right(void *arg) { (void)arg;
    mv_lock(&m);
    while (mv_load(&full) == 0) mv_wait(&not_empty, &m);
    get_item(); mv_signal(&not_full);
    mv_unlock(&m);
}
static void buffer_right(void *arg) { (void)arg; run_buffer(producer_right, consumer_right); }

/* ---------- ch 31: semaphores --------------------------------------------- */

static mv_sem sem_empty, sem_full, sem_mutex, fork_[3], seats;

static void sem_setup(void) {
    mv_int_init(&full, "full", 0);
    mv_sem_init(&sem_empty, "empty", 1); mv_sem_init(&sem_full, "full", 0);
    mv_sem_init(&sem_mutex, "mutex", 1);
}
/* Figure 31.11: takes the mutex first and then goes to sleep holding it. */
static void sem_producer_bad(void *arg) { (void)arg;
    mv_down(&sem_mutex); mv_down(&sem_empty); put_item(); mv_up(&sem_full); mv_up(&sem_mutex);
}
static void sem_consumer_bad(void *arg) { (void)arg;
    mv_down(&sem_mutex); mv_down(&sem_full); get_item(); mv_up(&sem_empty); mv_up(&sem_mutex);
}
static void sem_buffer_bad(void *arg) { (void)arg;
    sem_setup();
    int p = mv_spawn(sem_producer_bad, NULL, "producer"), e = mv_spawn(sem_consumer_bad, NULL, "consumer");
    mv_join(p); mv_join(e);
}
/* Figure 31.12: the mutex only around the buffer itself. */
static void sem_producer(void *arg) { (void)arg;
    mv_down(&sem_empty); mv_down(&sem_mutex); put_item(); mv_up(&sem_mutex); mv_up(&sem_full);
}
static void sem_consumer(void *arg) { (void)arg;
    mv_down(&sem_full); mv_down(&sem_mutex); get_item(); mv_up(&sem_mutex); mv_up(&sem_empty);
}
static void sem_buffer(void *arg) { (void)arg;
    sem_setup();
    int p = mv_spawn(sem_producer, NULL, "producer"), e = mv_spawn(sem_consumer, NULL, "consumer");
    mv_join(p); mv_join(e);
}

/* Dining philosophers. Everyone takes the left fork first: a circle. */
static int seat_no[3] = { 0, 1, 2 };
static void philosopher(void *arg) {
    int i = *(int *)arg;
    mv_down(&fork_[i]); mv_down(&fork_[(i + 1) % 3]);
    mv_up(&fork_[i]); mv_up(&fork_[(i + 1) % 3]);
}
static void philosopher_fixed(void *arg) {   /* the last one takes the right fork first */
    int i = *(int *)arg, first = i, second = (i + 1) % 3;
    if (i == 2) { first = 0; second = 2; }
    mv_down(&fork_[first]); mv_down(&fork_[second]);
    mv_up(&fork_[first]); mv_up(&fork_[second]);
}
static void run_dinner(void (*eat)(void *)) {
    mv_sem_init(&fork_[0], "fork0", 1); mv_sem_init(&fork_[1], "fork1", 1); mv_sem_init(&fork_[2], "fork2", 1);
    int t[3];
    t[0] = mv_spawn(eat, &seat_no[0], "Asha"); t[1] = mv_spawn(eat, &seat_no[1], "Bilal");
    t[2] = mv_spawn(eat, &seat_no[2], "Chen");
    for (int i = 0; i < 3; i++) mv_join(t[i]);
}
static void dinner(void *arg) { (void)arg; run_dinner(philosopher); }
static void dinner_fixed(void *arg) { (void)arg; run_dinner(philosopher_fixed); }

/* ---------- ch 32: the two common bugs that are not deadlocks ------------- */

static mv_int proc_info, created;

/* Chapter 32.2 (MySQL): checked, then used. In between it became NULL. */
static void reader_thread(void *arg) { (void)arg;
    if (mv_aload(&proc_info) != 0)
        mv_check(mv_aload(&proc_info) != 0, "used proc_info after it became NULL");
}
static void clearer_thread(void *arg) { (void)arg; mv_astore(&proc_info, 0); }
static void atomicity(void *arg) { (void)arg;
    mv_int_init(&proc_info, "proc_info", 7);
    int a = mv_spawn(reader_thread, NULL, "reader"), b = mv_spawn(clearer_thread, NULL, "clearer");
    mv_join(a); mv_join(b);
}
/* Chapter 32.2 (Mozilla): the new thread runs before its creator is ready. */
static void worker_thread(void *arg) { (void)arg;
    mv_check(mv_aload(&created) == 1, "the worker used its handle before it was set");
}
static void order(void *arg) { (void)arg;
    mv_int_init(&created, "handle", 0);
    int t = mv_spawn(worker_thread, NULL, "worker");
    mv_astore(&created, 1);          /* mThread = PR_CreateThread(...) */
    mv_join(t);
}

/* ---------- two bugs you have met yourself --------------------------------- */

/* threads-practice: join() while holding the lock the other thread needs. */
static void needs_lock(void *arg) { (void)arg; mv_lock(&m); mv_unlock(&m); }
static void join_with_lock(void *arg) { (void)arg;
    mv_mutex_init(&m, "m");
    int t = mv_spawn(needs_lock, NULL, "worker");
    mv_lock(&m);
    mv_join(t);
    mv_unlock(&m);
}

/* BattiGul: a query inside a query. Each request already holds one database
 * connection and asks for a second one, from a pool of two. */
static void nested_query(void *arg) { (void)arg;
    mv_down(&seats);                 /* outer query */
    mv_down(&seats);                 /* query inside the RowMapper */
    mv_up(&seats); mv_up(&seats);
}
static void connection_pool(void *arg) { (void)arg;
    mv_sem_init(&seats, "pool", 2);
    int a = mv_spawn(nested_query, NULL, "request1"), b = mv_spawn(nested_query, NULL, "request2");
    mv_join(a); mv_join(b);
}

/* ---------- the same old bug in new clothes -------------------------------- */

/* Two AI agents are told to book the last seat. Each one looks, decides and
 * acts. The time between look and act is seconds, not nanoseconds. */
static mv_int seats_left;
static void agent(void *arg) { (void)arg;
    if (mv_aload(&seats_left) > 0) {          /* tool call 1: search      */
        int now = mv_add(&seats_left, -1);    /* tool call 2: book        */
        mv_check(now > 0, "the last seat was sold twice");
    }
}
static void careful_agent(void *arg) { (void)arg;
    for (;;) {
        int seen = mv_aload(&seats_left);
        if (seen == 0) return;
        if (mv_cas(&seats_left, seen, seen - 1)) return;  /* book only if nothing changed */
    }
}
static void run_agents(void (*how)(void *)) {
    mv_int_init(&seats_left, "seats", 1);
    int a = mv_spawn(how, NULL, "agent1"), b = mv_spawn(how, NULL, "agent2");
    mv_join(a); mv_join(b);
    mv_check(mv_aload(&seats_left) == 0, "the number of seats is wrong");
}
static void agents(void *arg) { (void)arg; run_agents(agent); }
static void agents_cas(void *arg) { (void)arg; run_agents(careful_agent); }

const mv_case mv_cases[] = {
    { "counter",         "ch 26", "two threads add 1 without a lock",               WRONG, counter_race },
    { "counter-locked",  "ch 28", "the same with a lock",                           FINE,  counter_locked },
    { "flag-lock",       "ch 28", "a lock made of test, then set",                  WRONG, flag_lock },
    { "swap-lock",       "ch 28", "a spin lock with test-and-set",       FINE,  swap_lock },
    { "peterson",        "ch 28", "a lock without special instructions",            FINE,  peterson },
    { "ticket-lock",     "ch 28", "take a number, wait for your turn",              FINE,  ticket_lock },
    { "list",            "ch 29", "two inserts into a list, no lock",               WRONG, list_race },
    { "list-cas",        "ch 32", "the same, lock-free with compare-and-swap",      FINE,  list_cas },
    { "lost-wakeup",     "ch 30", "signal arrives just before the sleep",           STUCK, lost_wakeup },
    { "wakeup-right",    "ch 30", "state variable, lock and while",                 FINE,  wakeup_right },
    { "buffer-if",       "ch 30", "producer/consumer: if instead of while",         WRONG, buffer_if },
    { "buffer-one-cond", "ch 30", "producer/consumer: one condition for both",      STUCK, buffer_one_cond },
    { "buffer-right",    "ch 30", "producer/consumer: two conditions and while",    FINE,  buffer_right },
    { "sem-buffer-bad",  "ch 31", "goes to sleep while holding the mutex",          STUCK, sem_buffer_bad },
    { "sem-buffer",      "ch 31", "mutex only around the buffer",                   FINE,  sem_buffer },
    { "dinner",          "ch 31", "three philosophers, left fork first",            STUCK, dinner },
    { "dinner-fixed",    "ch 31", "one of them takes the right fork first",         FINE,  dinner_fixed },
    { "atomicity",       "ch 32", "MySQL: checked, then used",                      WRONG, atomicity },
    { "order",           "ch 32", "Mozilla: the thread starts too early",           WRONG, order },
    { "join-with-lock",  "yours", "join() while holding the lock",               STUCK, join_with_lock },
    { "connection-pool", "yours", "BattiGul: a query inside a query",            STUCK, connection_pool },
    { "agents",          "future", "two AI agents book the last seat",           WRONG, agents },
    { "agents-cas",      "future", "book only if nothing changed since the look", FINE, agents_cas },
};
const int mv_case_count = sizeof mv_cases / sizeof mv_cases[0];
