# 1 · cage: a locked room for AI-written code

*Read after OSTEP chapter 6.*

You hire a painter you have never met. You do not give them the keys to the house. You bring them into one room, and that
room is a **copy** of your room. They can paint, break or throw away whatever they like. In the evening you look through
the door and decide: make my real room like this, or forget it.

That is how you want to run code that an AI wrote. It is probably fine, but you did not read it.

| In the story | In the operating system |
|---|---|
| the painter | a process |
| the room without other doors | **namespaces**: own files, own process numbers, own network |
| the copy of your room | an **overlay**: reads come from the real project, writes go into a layer above it |
| the porter at the door | a **system call filter**: the only way out goes past it |
| the evening look | the list of changes, and "keep these changes? [y/N]" |

## 1. See it work first

```powershell
.\run 1 demo
```

A pretend AI agent repairs a bug. It also tries to steal your SSH keys, your passwords and your environment variables, and
to send them away. Then it deletes the only copy of the wedding photos. Read the report at the end, and answer `n`.

Then use it on a real project inside Ubuntu (not under `/mnt/c`, see the limits):

```
./run.sh 1 --dir ~/myproject --hide .env -- python3 script.py
```

## 2. Guess first

1. A function call takes about 1 nanosecond. How long does a system call take that does almost nothing? And a switch to another process?
2. The program in the cage runs `while (true) x++`. Is that slower than outside?
3. The program deletes a file of the project. Where does the overlay write down that something is *gone*?

<details><summary>Answers</summary>

1. Run `.\run 1 cost`. Measured here: function 1 ns, system call about 200 ns, context switch 3,400 to 4,600 ns.
   This is why a program that makes a system call per byte is slow.
2. No. It runs directly on the CPU, and nobody looks at its instructions. That is the "direct" in **limited direct
   execution**. Only system calls get slower, and only the ones we ask about: `open` and `close` together went from about
   3,900 to 51,000 ns with `--watch`, because every `open` now wakes up a second process.
3. It puts a special file with the same name into the upper layer, a "whiteout". See the top of `changes.c`.

</details>

## 3. The code, in five steps

About 650 lines. Read them in this order.

| Step | Open | What to understand |
|---|---|---|
| 1 | `cage.c`, the comment at the top, then `main()` | Two processes. The parent creates a child in a new world, waits, and answers questions |
| 2 | `room.c`, from the bottom: `room_enter()`, `start_program()` | fork, exec, wait (ch 5). Why is there a process between the parent and the program? |
| 3 | `room.c`, `build()` | How a file system is put together that contains only what we show |
| 4 | `gate.c`, `gate_install()` | The filter. It is a tiny program that runs inside the kernel at every system call |
| 5 | `gate.c`, `gate_answer()` and `connect_for()` | Our process plays operating system: trap, look, act, return |

`changes.c` is for later, when you have read chapter 39.

## 4. The ideas, with the place to see them

| Idea | In one sentence | Where |
|---|---|---|
| fork + exec (ch 5) | First copy the process, then change its program. Between the two you can prepare the room | `room_enter`, `start_program` |
| Zombie and orphan (ch 5) | Somebody must wait for every dead child. In the room that is process 1 | `room_enter`, the `while` loop |
| User and kernel mode (ch 6) | A process can calculate alone, but for everything else it must ask | `gate.c`, top |
| Trap (ch 6) | The jump into the kernel with a number that says what you want | `gate_install` compares that number |
| Timer (ch 6) | Without a clock, an endless loop would own the machine | `cage.c`, `deadline` |
| Address space (ch 13) | Its size can be limited | `start_program`, `RLIMIT_AS` |
| Copy-on-write (ch 23) | Copy only when somebody writes | `build`, the overlay |
| Check, then use (ch 32) | If somebody can change the value between the two, the check is worthless | comment above `connect_for` |

## 5. Where people get tripped up

**Wrong idea:** "The filter checks the file name in `open()`. If it is `/home/me/.ssh`, refuse."

It sounds right, and it is a hole. The name is in the *program's* memory. A second thread can change it after you have
looked and before the kernel uses it:

```
you:              read the name: "notes.txt"   ->  fine, go on
other thread:                                       name = "/home/me/.ssh/id_rsa"
kernel:                                                  opens the name ... 
```

**Right idea:** do not judge names. Build a room in which the secret file *does not exist*. Then there is nothing to check.
In cage, the list of opened files is only a report. The room is the protection.

## 6. Break it yourself

Change one thing, then run `.\run test 1`. Guess which test fails before you look. Undo it afterwards.

| Break | Where | What happens |
|---|---|---|
| 1. Delete `CLONE_NEWNET` | `cage.c` | It reaches a web server on your computer |
| 2. Delete `environ = environment;` | `room.c` | Your API keys are visible again |
| 3. Show `/usr` with `1` instead of `0` | `room.c`, `build()` | Only one test notices. Why can it still not overwrite `python3`? |
| 4. Delete the `close_range` line | `room.c` | A file that the parent forgot to close is open in the room. No namespace helps against that |

## 7. Build something

1. Easy: add `--env NAME` to let one environment variable in.
2. Medium: show a summary at the end: how many files were read in which directory (use what `--watch` collects).
3. Hard: turn the list of refused calls into a list of *allowed* calls. Find out with `--watch`-like notes what gcc needs.

## 8. Questions an interviewer will ask

Cover the right side and answer aloud first.

| Question | Where the answer is |
|---|---|
| What is a container really? | `build()` and the `world` flags in `cage.c`. It is not one thing, it is five or six kernel features together |
| Difference between a container and a virtual machine? | Here both worlds use the same kernel. A bug in the kernel opens the door. A VM has its own kernel |
| Why do fork and exec exist as two calls? | `start_program()`: everything between them |
| Why is `io_uring` switched off? | Comment above `unknown[]` in `gate.c` |

## Honest limits

- It shares the kernel with you. A hole in the Linux kernel is a hole in the cage. For code from an attacker, use a virtual machine.
- The list of refused system calls is a "refuse" list. An "allow" list is stricter.
- The project must be in the Linux file system (for example `~/myproject`). Overlays do not work on `/mnt/c`.
- What it can see, it can read: everything in the project directory, except what you `--hide`.
- The limit on memory is per process, not for all processes together.
- It leaves empty `/tmp/cage-...` directories behind. `.\run 1 demo` leaves its play project in `~/.tomorrow-os`.
