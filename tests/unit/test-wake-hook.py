#!/usr/bin/env python3
"""Compile the integrated wake predicate on the build host, never locally.

Only temporary fixtures reverse the maintained patch. No source tree is modified.
Mocks test policy selection, not concurrent scheduler/locking correctness.
"""
import argparse
from pathlib import Path
import shutil
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--cc", default="cc")
args = parser.parse_args()
root = Path(__file__).resolve().parents[2]
patch = root / "kernel/patches/6.6/monitor/0002-sched-cache-local-wake-policy.patch"


def predicate(source):
    start = source.index("static inline bool ttwu_queue_cond(")
    end = source.index("\n}\n\nstatic bool ttwu_queue_wakelist", start) + 2
    return source[start:end]


prelude = r'''
#include <stdbool.h>
struct task_struct { const bool *cpus_ptr; };
struct rq { unsigned int nr_running; };
extern bool active, allowed, shared;
extern int current_cpu;
extern struct rq queues[2];
#ifndef __always_inline
#define __always_inline inline __attribute__((always_inline))
#endif
static inline bool cpu_active(int cpu) { (void)cpu; return active; }
static inline bool cpumask_test_cpu(int cpu, const bool *mask)
{ (void)cpu; return *mask; }
static inline int smp_processor_id(void) { return current_cpu; }
static inline bool cpus_share_cache(int a, int b) { return a == b || shared; }
static inline struct rq *cpu_rq(int cpu) { return &queues[cpu]; }
'''
entry = r'''
bool call_policy(struct task_struct *task, int cpu)
{ return ttwu_queue_cond(task, cpu); }
'''
harness = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
struct task_struct { const bool *cpus_ptr; };
struct rq { unsigned int nr_running; };
bool active, allowed, shared;
int current_cpu;
struct rq queues[2];
extern bool call_policy(struct task_struct *, int);
int main(void)
{
    struct task_struct task = { .cpus_ptr = &allowed };
    unsigned int a, m, s, here, target, running, count = 0;
    for (a = 0; a < 2; a++)
    for (m = 0; m < 2; m++)
    for (s = 0; s < 2; s++)
    for (here = 0; here < 2; here++)
    for (target = 0; target < 2; target++)
    for (running = 0; running < 3; running++) {
        bool cross_cache = here != target && !s;
        bool expected = a && m && (cross_cache ||
            (!SELECTED && here != target && !running));
        active = a; allowed = m; shared = s; current_cpu = here;
        queues[target].nr_running = running;
        assert(call_policy(&task, target) == expected);
        count++;
    }
    printf("wake policy matrix passed: selected=%d cases=%u\n", SELECTED, count);
    return 0;
}
'''

with tempfile.TemporaryDirectory(prefix="gflux-wake-hook-") as directory:
    temp = Path(directory)
    for relative in ("kernel/sched/core.c", "arch/gflux/include/asm/smp.h"):
        destination = temp / "source" / relative
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(root / "kernel/linux-6.6" / relative, destination)
    integrated = (temp / "source/kernel/sched/core.c").read_text()
    subprocess.run(["git", "apply", "--reverse", "--directory=source", str(patch)],
                   cwd=temp, check=True)
    original = (temp / "source/kernel/sched/core.c").read_text()
    arch = (temp / "source/arch/gflux/include/asm/smp.h").read_text()
    start = integrated.index("#ifndef arch_ttwu_queue_same_cache")
    default = integrated[start:integrated.index("#endif", start) + len("#endif")]
    start = arch.index("#define arch_ttwu_queue_same_cache")
    override = arch[start:arch.index("\n}", start) + 2]
    variants = {
        "original": predicate(original),
        "default": default + "\n" + predicate(integrated),
        "gflux": override + "\n" + default + "\n" + predicate(integrated),
    }
    (temp / "harness.c").write_text(harness)
    for name, body in variants.items():
        source = temp / (name + ".c")
        obj = temp / (name + ".o")
        source.write_text(prelude + body + entry)
        subprocess.run([args.cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                        "-c", str(source), "-o", str(obj)], check=True)
        executable = temp / (name + "-test")
        subprocess.run([args.cc, "-O2", "-DSELECTED=" + str(int(name == "gflux")),
                        str(temp / "harness.c"), str(obj), "-o", str(executable)],
                       check=True)
        subprocess.run([str(executable)], check=True)
        subprocess.run(["objcopy", "--only-section=.text", "-O", "binary",
                        str(obj), str(temp / (name + ".text"))], check=True)
    if (temp / "original.text").read_bytes() != (temp / "default.text").read_bytes():
        raise SystemExit("generic default changed generated predicate code")
    print("generic default predicate .text is byte-identical to original")
