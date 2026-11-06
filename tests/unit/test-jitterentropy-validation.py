#!/usr/bin/env python3
"""Exercise the production first-use validation with concurrent transforms."""
import argparse
from pathlib import Path
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--cc", default="cc")
args = parser.parse_args()
root = Path(__file__).resolve().parents[2]
source = (root / "kernel/linux-6.6/crypto/jitterentropy-kcapi.c").read_text()
start = source.index("/* Timer eligibility")
implementation = source[start:source.index("static int jent_kcapi_init(", start)]
prelude = r'''
#include <assert.h>
#include <stdbool.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
struct mutex { pthread_mutex_t lock; };
#define __MUTEX_INITIALIZER(name) { PTHREAD_MUTEX_INITIALIZER }
#define mutex_lock(m) assert(!pthread_mutex_lock(&(m)->lock))
#define mutex_unlock(m) assert(!pthread_mutex_unlock(&(m)->lock))
struct crypto_shash { int id; };
struct shash_desc { struct crypto_shash *tfm; unsigned int scratch; };
static unsigned int calls;
static int verdict;
static void crypto_shash_init(struct shash_desc *desc) { desc->scratch = 0; }
static int jent_entropy_init(struct shash_desc *desc)
{
    assert(desc->tfm && !desc->scratch);
    calls++;
    desc->scratch = 123;
    return verdict;
}
static void shash_desc_zero(struct shash_desc *desc) { memset(desc, 0, sizeof(*desc)); }
'''
harness = r'''
static void *transform(void *argument)
{
    struct crypto_shash hash = { .id = (int)(long)argument };
    struct shash_desc desc = { .tfm = &hash };
    assert(jent_validate(&desc) == verdict);
    assert(desc.tfm == &hash);
    return NULL;
}
int main(void)
{
    for (int result = 0; result < 2; result++) {
        pthread_t threads[16];
        validation.checked = false;
        validation.result = 0;
        calls = 0;
        verdict = result;
        for (long i = 0; i < 16; i++)
            assert(!pthread_create(&threads[i], NULL, transform, (void *)i));
        for (int i = 0; i < 16; i++)
            assert(!pthread_join(threads[i], NULL));
        assert(calls == 1 && validation.checked && validation.result == result);
    }
    puts("Jitter validation passed: success, failure, concurrent first use, descriptor ownership");
}
'''
with tempfile.TemporaryDirectory(prefix="gflux-jitter-validation.") as directory:
    path = Path(directory)
    (path / "test.c").write_text(prelude + implementation + harness)
    subprocess.run([args.cc, "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", "-pthread",
                    str(path / "test.c"), "-o", str(path / "test")], check=True)
    subprocess.run([str(path / "test")], check=True)
