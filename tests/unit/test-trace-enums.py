#!/usr/bin/env python3
"""Check the production enum lexer, lookup isolation and ordered fallbacks."""
import argparse
from pathlib import Path
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--cc", default="cc")
args = parser.parse_args()
root = Path(__file__).resolve().parents[2]
source = (root / "gflux-r3/kernel/trace/trace_events.c").read_text()
start = source.index("static char *eval_replace(")
implementation = source[start:source.index("\nstatic void add_str_to_module", start)]
prelude = r'''
#include <assert.h>
#include <stdbool.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define WARN_ON_ONCE(condition) (condition)
struct trace_eval_map {
    const char *system, *eval_string;
    unsigned long eval_value;
};
struct trace_event_class { const char *system; };
struct trace_event_call { struct trace_event_class *class; char *print_fmt; };
'''
harness = r'''
static void check(const char *input, const char *expected,
                  struct trace_eval_map **maps, int count, bool fast)
{
    struct trace_event_class cls = { "test" };
    struct trace_event_call call = { &cls, strdup(input) };
    bool words = eval_maps_are_words(&call, maps, count);

    assert(words == fast);
    if (words)
        update_event_printk(&call, maps, count, true);
    else
        for (int i = 0; i < count; i++)
            if (maps[i]->system == cls.system)
                update_event_printk(&call, &maps[i], 1, false);
    if (strcmp(call.print_fmt, expected)) {
        fprintf(stderr, "%s: expected %s, got %s\n", input, expected, call.print_fmt);
        abort();
    }
    free(call.print_fmt);
}

int main(void)
{
    struct trace_eval_map values[] = {
        { "test", "BBB", 2 }, { "test", "AAA", 1 }, { "test", "CCC", 3 },
        { "other", "AAA", 99 }, { "test", "sizeof(long)", 8 },
        { "test", "NEGATIVE", (unsigned long)-1 }, { "test", "X", 123 },
    };
    struct trace_eval_map *maps[] = {
        &values[0], &values[1], &values[2], &values[3],
        &values[4], &values[5], &values[6],
    };

    check("AAA BBB CCC", "1 2 3", maps, 4, true);
    check("REC->AAA + BBB", "REC->AAA + 2", maps, 4, true);
    check("REC.AAA + CCC", "REC.AAA + 3", maps, 4, true);
    check("AAA_BBB + AAA", "AAA_BBB + 1", maps, 4, true);
    check("\"AAA BBB\" + CCC", "\"AAA BBB\" + 3", maps, 4, true);
    check("12AAA + BBB", "12AAA + 2", maps, 4, true);
    check("AAA->BBB", "1->BBB", maps, 4, false);
    check("AAA.BBB", "1.BBB", maps, 4, false);
    check("\\AAA + BBB", "\\AAA + 2", maps, 4, false);
    check("sizeof(long) + AAA", "8 + 1", maps, 5, false);
    check("NEGATIVE + AAA", "-1 + 1", maps, 6, false);
    check("X + AAA", "X + 1", maps, 7, false);
    check("AAA", "AAA", maps, 0, false);
    puts("trace enums passed: literals, members, quotes, bounds, systems, fallbacks");
}
'''
with tempfile.TemporaryDirectory(prefix="gflux-trace-enums.") as directory:
    path = Path(directory)
    (path / "test.c").write_text(prelude + implementation + harness)
    subprocess.run([args.cc, "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
                    str(path / "test.c"), "-o", str(path / "test")], check=True)
    subprocess.run([str(path / "test")], check=True)
