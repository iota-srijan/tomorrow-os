"""Trains the tiny language model that pagedmind runs, and writes model.bin.

You do not need this file to understand the project, and you do not need to run
it: model.bin is included. It is here so that nothing about the model is a secret.

The text comes from the little grammar below, so there is no data set to
download. The model predicts one character at a time. Two kinds of lines:

    q: why did the thread sleep? a: because the lock was taken.        (short)
    story: one night the scheduler ... the end.                        (long)

A line break means "I am done". How long an answer gets is therefore decided by
the model while it writes, and nobody knows it in advance. That matters for
scheduling (OSTEP ch 8).
"""
import random, struct, sys, time
import torch
import torch.nn as nn
import torch.nn.functional as F

CHARS = "\n abcdefghijklmnopqrstuvwxyz.,:?'-"
CTX, DIM, HEADS, LAYERS = 512, 64, 4, 3

who = ["the scheduler", "the kernel", "a small thread", "the old process", "a young process", "the disk", "the page table",
       "the cleaner", "a sleepy thread", "the memory manager", "the parent", "the last child", "a curious program"]
thing = ["a lock", "a page", "a file", "the cpu", "a ticket", "an empty frame", "a lost signal", "a block", "the buffer", "a pointer"]
place = ["in the ready queue", "at the end of the heap", "near the boot sector", "in a quiet segment", "behind the cache", "on the stack"]
did = ["found", "lost", "wanted", "waited for", "borrowed", "shared", "counted", "gave back", "copied", "asked for"]
feel = ["was happy", "was tired", "had to wait", "went to sleep", "woke up", "was not afraid", "ran again", "smiled"]
link = ["then", "after that", "a moment later", "but", "so", "in the end", "at midnight"]
why = [("did the thread sleep", "because the lock was taken"), ("did the process stop", "because its time slice was over"),
       ("is the disk slow", "because the arm has to move"), ("do we need pages", "because holes waste memory"),
       ("did the program crash", "because it touched a page that was not its own"), ("do threads need locks", "because two of them may write at once"),
       ("is the cache fast", "because it is small and near"), ("did nobody wake up", "because the signal came too early"),
       ("does the kernel copy late", "because most copies are never needed"), ("do we write a log first", "because the power may fail")]
what = [("a process", "a running program"), ("a frame", "a piece of real memory"), ("a page fault", "a page that is not here yet"),
        ("a deadlock", "a circle of waiting"), ("a thread", "a place in the code that runs"), ("a context switch", "a change of who runs"),
        ("a journal", "a promise written before the work"), ("a zombie", "a child nobody waited for")]


def sentence(r):
    k = r.randrange(4)
    if k == 0: return f"{r.choice(who)} {r.choice(did)} {r.choice(thing)} {r.choice(place)}."
    if k == 1: return f"{r.choice(link)} {r.choice(who)} {r.choice(feel)}."
    if k == 2: return f"{r.choice(link)} {r.choice(who)} {r.choice(did)} {r.choice(thing)}."
    return f"{r.choice(who)} {r.choice(feel)} and {r.choice(did)} {r.choice(thing)}."


def line(r):
    if r.random() < 0.5:
        if r.random() < 0.5: q, a = r.choice(why); return f"q: why {q}? a: {a}.\n"
        q, a = r.choice(what); return f"q: what is {q}? a: {a}.\n"
    return "story: one night " + " ".join(sentence(r) for _ in range(r.randint(4, 8))) + " the end.\n"


class RMSNorm(nn.Module):
    def __init__(self): super().__init__(); self.w = nn.Parameter(torch.ones(DIM))
    def forward(self, x): return x * self.w / torch.sqrt(x.pow(2).mean(-1, keepdim=True) + 1e-5)


class Block(nn.Module):
    def __init__(self):
        super().__init__()
        self.n1, self.n2 = RMSNorm(), RMSNorm()
        self.q, self.k, self.v, self.o = (nn.Linear(DIM, DIM, bias=False) for _ in range(4))
        self.up, self.down = nn.Linear(DIM, 4 * DIM, bias=False), nn.Linear(4 * DIM, DIM, bias=False)

    def forward(self, x):
        B, T, _ = x.shape
        split = lambda y: y.view(B, T, HEADS, DIM // HEADS).transpose(1, 2)
        h = self.n1(x)
        a = F.scaled_dot_product_attention(split(self.q(h)), split(self.k(h)), split(self.v(h)), is_causal=True)
        x = x + self.o(a.transpose(1, 2).reshape(B, T, DIM))
        return x + self.down(F.relu(self.up(self.n2(x))))


class Model(nn.Module):
    def __init__(self):
        super().__init__()
        self.tok, self.pos = nn.Embedding(len(CHARS), DIM), nn.Embedding(CTX, DIM)
        self.blocks = nn.ModuleList(Block() for _ in range(LAYERS))
        self.norm, self.out = RMSNorm(), nn.Linear(DIM, len(CHARS), bias=False)

    def forward(self, t):
        x = self.tok(t) + self.pos(torch.arange(t.shape[1]))
        for b in self.blocks: x = b(x)
        return self.out(self.norm(x))


def main():
    torch.manual_seed(1)
    r = random.Random(1)
    steps = int(sys.argv[1]) if len(sys.argv) > 1 else 2500
    ids = {c: i for i, c in enumerate(CHARS)}
    model = Model()
    opt = torch.optim.AdamW(model.parameters(), lr=3e-3, weight_decay=0.01)
    sched = torch.optim.lr_scheduler.OneCycleLR(opt, 4e-3, total_steps=steps)
    t0 = time.time()
    for step in range(steps):
        # every sample starts at the beginning of a line, as a request does
        batch = torch.zeros(24, 385, dtype=torch.long)
        for row in batch:
            s = ""
            while len(s) < 385: s += line(r)
            row[:] = torch.tensor([ids[c] for c in s[:385]])
        loss = F.cross_entropy(model(batch[:, :-1]).flatten(0, 1), batch[:, 1:].flatten())
        opt.zero_grad(); loss.backward(); opt.step(); sched.step()
        if step % 100 == 0 or step == steps - 1: print(f"step {step} loss {loss.item():.3f} {time.time() - t0:.0f}s", flush=True)

    with open("model.bin", "wb") as f:
        f.write(struct.pack("<5i", 0x444E494D, len(CHARS), CTX, DIM, LAYERS))
        write = lambda t: f.write(t.detach().numpy().astype("<f4").tobytes())
        write(model.tok.weight); write(model.pos.weight)
        for b in model.blocks:
            for t in (b.n1.w, b.q.weight, b.k.weight, b.v.weight, b.o.weight, b.n2.w, b.up.weight, b.down.weight): write(t)
        write(model.norm.w); write(model.out.weight)
    # a reference for the C version: the same input must give the same numbers
    with torch.no_grad():
        text = "q: what is a page fault? a: "
        logits = model(torch.tensor([[ids[c] for c in text]]))[0, -1]
    with open("model_check.txt", "w", newline="\n") as f: f.write(" ".join(f"{v:.5f}" for v in logits.tolist()) + "\n")


if __name__ == "__main__":
    main()
