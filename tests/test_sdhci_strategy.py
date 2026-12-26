"""Run the real block strategy against a small host-side disk/buffer model."""
import pathlib
import shutil
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]


@unittest.skipUnless(shutil.which('cc'), 'C compiler required')
class StrategyTests(unittest.TestCase):
    def test_read_bounds_and_read_only_errors(self):
        source = (ROOT / 'drivers/board/sdhci.c').read_text()
        begin = source.index('static void\nsargo_sdhci_strategy(')
        end = source.index('\nstatic int\nsargo_sdhci_ioctl', begin)
        strategy = source[begin:end]
        prelude = r'''
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#define SDHCI_BLOCK 512u
#define SDHCI_BOUNCE_BLOCKS 128u
#define SDHCI_BOUNCE_BYTES (SDHCI_BLOCK * SDHCI_BOUNCE_BLOCKS)
#define B_READ 1
#define MIN(a,b) ((a)<(b)?(a):(b))
typedef char *caddr_t;
typedef uintptr_t vm_offset_t;
typedef long long daddr64_t;
typedef int boolean_t;
struct vnode { int x; };
typedef struct buffer { long long block; unsigned count, flags, resid; int error; char data[1024]; } *buf_t;
static struct { uint64_t nblocks, first_block; uint32_t secsize; uint32_t bounce[SDHCI_BOUNCE_BYTES / 4]; } ss;
static int sargo_sdhci_lock, reads;
static int buf_flags(buf_t b) { return b->flags; }
static long long buf_blkno(buf_t b) { return b->block; }
static unsigned buf_count(buf_t b) { return b->count; }
static void buf_setresid(buf_t b, unsigned x) { b->resid=x; }
static void buf_seterror(buf_t b, int x) { b->error=x; }
static void buf_biodone(buf_t b) { (void)b; }
static int buf_map(buf_t b, caddr_t *p) { *p=b->data; return 0; }
static void buf_unmap(buf_t b) { (void)b; }
static void lck_mtx_lock(int *p) { (void)p; }
static void lck_mtx_unlock(int *p) { (void)p; }
static int sdhci_read_blocks(uint64_t lba, uint32_t nblks) { reads++; memset(ss.bounce, (int)lba, nblks * 512u); return 0; }
static void sargo_clean_dcache(vm_offset_t p, size_t n) { (void)p; (void)n; }
static struct vnode *buf_vnode(buf_t b) { (void)b; return NULL; }
static const char *vnode_getname(struct vnode *v) { (void)v; return NULL; }
static void vnode_putname(const char *p) { (void)p; }
static daddr64_t buf_lblkno(buf_t b) { return b->block; }
#ifndef __APPLE__
static char *strnstr(const char *s, const char *find, size_t n) { (void)n; return strstr(s,find); }
#endif
'''
        main = r'''
int main(void) {
    ss.secsize=512; ss.first_block=10; ss.nblocks=2;
    struct buffer a={.block=0,.count=512,.flags=0};
    sargo_sdhci_strategy(&a);
    if (a.error != EROFS || a.resid != 512 || reads) return 1;
    struct buffer b={.block=-1,.count=512,.flags=B_READ};
    sargo_sdhci_strategy(&b);
    if (b.error != EINVAL || b.resid != 512 || reads) return 2;
    struct buffer c={.block=2,.count=512,.flags=B_READ};
    sargo_sdhci_strategy(&c);
    if (c.error != EINVAL || c.resid != 512 || reads) return 3;
    struct buffer d={.block=1,.count=512,.flags=B_READ};
    sargo_sdhci_strategy(&d);
    if (d.error || d.resid || reads != 1 || d.data[0] != 11) return 4;
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp)
            (path / 'test.c').write_text(prelude + strategy + main)
            subprocess.run(['cc', '-std=c11', '-o', str(path / 'test'), str(path / 'test.c')], check=True, capture_output=True)
            subprocess.run([str(path / 'test')], check=True)
