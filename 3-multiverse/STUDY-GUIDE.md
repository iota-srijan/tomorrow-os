# 3 · multiverse: your threads in every timeline

*Read after OSTEP chapter 26. Come back after 28, 30, 31 and 32.*

Doctor Strange looks at 14 million futures to find the one in which they win. This program looks at all the futures of your
threads to find the one in which they **lose**.

Why do you need that? Because a thread bug is not "sometimes wrong". It is wrong in certain **orders** and right in all
others. A normal test shows you one order. It says "works", and it means "worked this time".

| In the story | In the program |
|---|---|
| a future | one order in which the threads take their steps (an *interleaving*) |
| Doctor Strange | the scheduler, which we wrote ourselves and which tries them all |
| telling the others what happened | the timeline it prints, and a number to play it again |

## 1. See it work first

```powershell
.\run 3 counter
```

Two threads add 1, and the result is 1. Read the timeline from top to bottom. Every column is a thread, and every line is one step.
Then see all 23 cases:

```powershell
.\run 3
```

And the same bug with **real** threads on your real CPU, 100,000 times:

```powershell
.\run 3 stress counter
```

## 2. Guess first

This is the best way to use this project, and the whole chapter 30 works like this: open `cases.c`, read **one** case, and decide
before you run it. Is it broken? In which order exactly?

1. `stress counter` runs the broken counter 100,000 times on real CPUs. How often does it go wrong?
2. `wakeup-right` uses `while (done == 0) wait()`. Change it to `if`. Does it break? → exercise 1 below
3. Three philosophers each take the left fork first. How many of the orders end in a deadlock: most, some, or very few?

<details><summary>Answers</summary>

1. When it was measured here: **zero times**. multiverse needs 10 timelines. Here are some more, with 100,000 tries each:

| Case | Real CPU | multiverse finds it in timeline |
|---|---|---|
| `counter` | never failed | 10 |
| `flag-lock` | never failed | 145 |
| `dinner` | never failed | 166 |
| `agents` | never failed | 9 |
| `list` | after 83,808 tries | 11 |
| `lost-wakeup` | after 4,932 tries | 4 |
| `atomicity` | after 9,444 tries | 9 |

   To be fair: each try starts new threads, and the first one is often done before the second one begins. A cleverer stress test
   would fail more often. But you would still not know whether it found *everything*. Your numbers will differ. That is the point.

2. No! With one waiter and one signal it is still correct here. `if` breaks when a **third** thread can take the thing away between the
   signal and the moment you wake up. Look at `buffer-if`. (Real systems may also wake you without any signal, so always write `while`.)
3. Very few. The first one was found in timeline 166. That is why deadlocks appear in production and not on your laptop.

</details>

## 3. The code, in five steps

| Step | Open | What to understand |
|---|---|---|
| 1 | `cases.c` | Read it along with the chapters. These are the book's figures as programs |
| 2 | `mv.h` | The thread library. It looks like pthreads, but every operation goes through a function |
| 3 | `engine.c` part 1 | A **context switch** in ten lines of assembly. Draw both stacks on paper |
| 4 | `engine.c` parts 2 and 3 | One run: every thread says what it wants to do next, then the scheduler picks one |
| 5 | `engine.c` part 4 | Going through all orders. It is the backtracking you know from DSA (N-Queens) |

Part 5 (vector clocks) finds data races. Skip it the first time.

### How can it try *every* order?

Two threads with 10 steps each already have 184,756 orders. Two ideas make it possible:

1. **Simplest first.** Try all orders with 0 interruptions, then 1, then 2, then the rest. Every bug in `cases.c` needs at most 2.
2. **Skip twins.** If A touches only `x` and B only `y`, then "A, B" and "B, A" end the same. One of them is enough.

On 811 random programs: 1,343,307 orders by brute force, 5,601 with the two ideas, and **the same set of endings**. That comparison is the main test.

## 4. The ideas, with the place to see them

| Idea | In one sentence | Case |
|---|---|---|
| Race condition (ch 26) | `x = x + 1` is three steps, and somebody can come in between | `counter` |
| Test-and-set (ch 28) | Looking and taking must be **one** step | `flag-lock` is wrong, `swap-lock` is right |
| Lost wakeup (ch 30) | The signal came before the sleep, and nobody heard it | `lost-wakeup` |
| while, not if (ch 30) | Awake does not mean it is still there | `buffer-if` |
| Two conditions (ch 30) | With one, you may wake the wrong kind of thread | `buffer-one-cond` |
| Order of locks (ch 31, 32) | Sleeping while you hold the mutex locks everybody out | `sem-buffer-bad` |
| Deadlock (ch 32) | A circle of waiting. Break the circle at one place | `dinner`, `dinner-fixed` |
| Compare-and-swap (ch 28, 32) | "Write this, but only if nothing changed since I looked" | `list-cas` |

Two cases (the group `yours`) are bugs from **my own projects**. `join-with-lock` is a deadlock from my Java threads practice: `join()` while holding the lock
that the other thread needs. `connection-pool` is from [BattiGul](https://github.com/iota-srijan/battigul): every request holds one database connection and asks for a second one.

And two are from the future. `agents`: two AI agents see one free seat, and both book it. It is the bug from 1960 again. Only, the gap between
"look" and "act" is now seconds long.

### The same in Java

| Here | Java |
|---|---|
| `mv_lock` / `mv_unlock` | `synchronized`, `ReentrantLock` |
| `mv_wait` / `mv_signal` / `mv_broadcast` | `wait` / `notify` / `notifyAll` |
| `mv_down` / `mv_up` | `Semaphore.acquire` / `release` |
| `mv_cas` | `AtomicInteger.compareAndSet` |

## 5. Where people get tripped up

**Wrong idea:** "I ran it a million times, so it is correct."

**Right idea:** a million runs may be the same order a million times. Ask instead: is there **any** order in which it breaks? If you want
to convince an interviewer, do not say "I tested it". Show the order, or show why no such order exists.

## 6. Break it yourself

Edit `cases.c`, guess, then run `.\run 3 wakeup-right`. **Careful: not all of these break it.**

| Change | Where |
|---|---|
| 1. `while` to `if` | `wakeup_right()` |
| 2. Signal first, then set `done = 1` (both still inside the lock) | `child_with_lock()` |
| 3. Signal after the unlock | `child_with_lock()` |
| 4. A pool of 3 connections instead of 2 | `connection_pool()` |

<details><summary>What happens</summary>

None of them fails! 1 to 3 are fine because the lock keeps "check" and "sleep" together. 4 is fine because with 2 requests and 3
connections, one of them can always get its second one. The rule behind it: requests × (connections per request − 1) + 1.
So 2 × 1 + 1 = 3. Now try 3 requests with a pool of 3.

</details>

## 7. Build something

1. Easy: write your own case: two threads transfer money between two accounts, each locks "from" first and then "to". Add it to the table at the bottom of `cases.c`.
2. Medium: repair your case in two different ways.
3. Hard: build a reader-writer lock (ch 31.5) from semaphores, and let multiverse judge it.

## 8. Questions an interviewer will ask

| Question | Where the answer is |
|---|---|
| What happens in a context switch? | `engine.c` part 1 |
| Why `while` around `wait()`? | `.\run 3 buffer-if`, then tell the timeline in your own words |
| How would you find a bug that appears once a month? | Section 3 |
| How do you prevent a deadlock? | `dinner-fixed`. Then: lock order, try-lock, ask for everything at once |

## Honest limits

- It assumes that all threads see all writes in the same order. Real CPUs and compilers reorder more (Java's `volatile` is about that). A case that is "fine" here can still need `volatile`. The race report warns you about such places.
- Only small programs: up to 8 threads and a few dozen steps. A spin lock with three threads had more than 20 million orders and was not finished.
- The program must use the functions in `mv.h`. It cannot look into a finished program.
- The context switch is written for x86-64.
