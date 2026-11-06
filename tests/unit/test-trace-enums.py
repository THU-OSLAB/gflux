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
source = (root / "kernel/linux-6.6/kernel/trace/trace_events.c").read_text()
start = source.index("static char *eval_replace(")
implementation = source[start:source.index("\nstatic void add_str_to_module", start)]
start = source.index("static void update_event_fields(")
implementation += source[start:source.index("void trace_event_eval_update(", start)]
prelude = r'''
#include <assert.h>
#include <stdbool.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define WARN_ON_ONCE(condition) (condition)
#define sort(ptr, count, size, compare, swap) qsort(ptr, count, size, compare)
struct trace_eval_map {
    const char *system, *eval_string;
    unsigned long eval_value;
};
struct ftrace_event_field { char *type; struct ftrace_event_field *next; };
struct list_head { struct ftrace_event_field *first; };
struct trace_event_class { const char *system; struct list_head fields; };
struct trace_event_call {
    struct trace_event_class *class;
    char *print_fmt;
    unsigned int flags;
    void *module;
};
#define TRACE_EVENT_FL_DYNAMIC 1
#define GFP_KERNEL 0
#define list_for_each_entry(field, head, member) \
    for (field = (head)->first; field; field = field->next)
static struct list_head *trace_get_fields(struct trace_event_call *call)
{
    return &call->class->fields;
}
static char *allocated[128];
static unsigned int nr_allocated;
static char *kstrdup(const char *s, int flags)
{
    (void)flags;
    assert(nr_allocated < 128);
    char *result = strdup(s);
    allocated[nr_allocated++] = result;
    return result;
}
#define kfree(ptr) free(ptr)
static void add_str_to_module(void *module, char *s)
{
    (void)module;
    (void)s;
}
'''
harness = r'''
static void check(const char *input, const char *expected,
                  struct trace_eval_map **maps, int count, bool fast)
{
    struct trace_event_class cls = { .system = "test" };
    struct trace_event_call call = { .class = &cls, .print_fmt = strdup(input) };
    struct trace_eval_map *system_maps[count ? count : 1];
    int system_count = 0;
    for (int i = 0; i < count; i++)
        if (maps[i]->system == cls.system)
            system_maps[system_count++] = maps[i];
    sort(system_maps, system_count, sizeof(*system_maps), compare_eval_words, NULL);
    bool words = eval_maps_are_words(cls.system, system_maps, system_count) &&
                 eval_format_has_words(&call, system_maps, system_count);

    assert(words == fast);
    if (words)
        update_event_printk(&call, system_maps, system_count, true);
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

static void check_field(const char *type, const char *expected,
                        struct trace_eval_map **maps, int count, bool matches)
{
    struct ftrace_event_field field = { .type = (char *)type };
    struct trace_event_class cls = { .system = "test", .fields = { &field } };
    struct trace_event_call call = { .class = &cls };

    assert(event_fields_have_evals(&call, maps, count) == matches);
    if (matches)
        for (int i = 0; i < count; i++)
            update_event_fields(&call, maps[i]);
    assert(!strcmp(field.type, expected));
    while (nr_allocated)
        free(allocated[--nr_allocated]);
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
    check("\"comm=\\\"AAA\\\"\" + BBB", "\"comm=\\\"AAA\\\"\" + 2", maps, 4, true);
    check("\"AAA->BBB\" + CCC", "\"AAA->BBB\" + 3", maps, 4, true);
    check("AAA\"BBB\"", "1\"2\"", maps, 4, false);
    check("sizeof(long) + AAA", "8 + 1", maps, 5, false);
    check("NEGATIVE + AAA", "-1 + 1", maps, 6, false);
    check("X + AAA", "X + 1", maps, 7, false);
    check("AAA", "AAA", maps, 0, false);
    struct trace_eval_map equal = { "test", "FOUR", 1000 };
    struct trace_eval_map *equal_maps[] = { &equal };
    check("FOUR + AAA", "1000", equal_maps, 1, false);
    struct trace_eval_map repeated = { "test", "AAA", 9 };
    struct trace_eval_map *repeated_maps[] = { &values[1], &repeated };
    check("AAA", "1", repeated_maps, 2, false);
    check_field("unsigned long", "unsigned long", maps, 3, false);
    check_field("char[16]", "char[16]", maps, 3, false);
    check_field("char[TASK_COMM_LEN]", "char[TASK_COMM_LEN]", maps, 3, false);
    check_field("char[AAA]", "char[1]", maps, 3, true);
    check_field("char[AAAB]", "char[1B]", maps, 3, true);
    check_field("long[sizeof(long)]", "long[8]", &maps[4], 1, true);
    puts("trace enums passed: literals, members, quotes, bounds, systems, fallbacks");
}
'''
with tempfile.TemporaryDirectory(prefix="gflux-trace-enums.") as directory:
    path = Path(directory)
    (path / "test.c").write_text(prelude + implementation + harness)
    subprocess.run([args.cc, "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
                    str(path / "test.c"), "-o", str(path / "test")], check=True)
    subprocess.run([str(path / "test")], check=True)
