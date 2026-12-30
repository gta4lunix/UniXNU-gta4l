#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host test for the 18.7.12 persona Data provisioning repair.

Extracts the two helper functions from gta4l-persona-data.patch unchanged and
compiles them against a fake vnode tree. Checks the four required paths and
their final owners/modes, idempotence on a second run, preservation of existing
keybag/manifest files, and refusal to replace a non-directory entry. No kernel,
image, seed or device is touched.
"""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
PATCH = ROOT / 'patches' / 'xnu-11417' / 'gta4l-persona-data.patch'
SERIES18 = [ROOT / 'patches' / 'xnu' / 'series-18',
            ROOT / 'patches' / 'xnu' / 'series-18-core']
SERIES17 = ROOT / 'patches' / 'xnu' / 'series'
PREFLASH = ROOT / 'scripts' / 'check-gta4l-preflash.py'

SEAM = r'''
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __APPLE__
#include <sys/types.h>
#endif
#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "persona seam: %s\n", #x); exit(1); } } while (0)
typedef struct proc *proc_t;
typedef struct vnode *vnode_t;
typedef struct vfs_context *vfs_context_t;
#ifndef __APPLE__
typedef uintptr_t user_addr_t;
#endif
#define NULLVP ((vnode_t)0)
#define VDIR 2
#define VREG 1
#define VNODE_LOOKUP_NOFOLLOW 0x00000001
#define ENAMETOOLONG 63
#define ENOENT 2
#define EEXIST 17
#define ENOTDIR 20
#define ENOMEM 12
#define EINVAL 22
struct mkdir_args { user_addr_t path; int mode; };
struct vnode_attr { int va_mode; uint32_t va_uid, va_gid; };
#define VATTR_INIT(va) do { memset((va), 0, sizeof(*(va))); } while (0)
#define VATTR_WANTED(va, field) ((void)(va), (void)0)
#define VATTR_SET(va, field, value) ((va)->field = (value))
#define VATTR_IS_SUPPORTED(va, field) ((void)(va), 1)
#define MAX_NODES 64
struct seam_node {
    char path[256];
    int is_dir;
    int mode;
    uint32_t uid, gid;
    char content[64];
};
static struct seam_node nodes[MAX_NODES];
static int node_count;
static int mkdir_calls, getattr_calls, setattr_calls;
static char last_kprintf[256];
static unsigned char scratch_mem[0x1000];
static struct vnode { int index; } vnode_pool[MAX_NODES];

static int find_node(const char *path)
{
    for (int i = 0; i < node_count; i++) {
        if (!strcmp(nodes[i].path, path)) {
            return i;
        }
    }
    return -1;
}
static void add_node(const char *path, int is_dir, int mode, uint32_t uid,
    uint32_t gid, const char *content)
{
    CHECK(node_count < MAX_NODES);
    struct seam_node *n = &nodes[node_count++];
    CHECK(strlen(path) < sizeof(n->path));
    strcpy(n->path, path);
    n->is_dir = is_dir;
    n->mode = mode;
    n->uid = uid;
    n->gid = gid;
    n->content[0] = 0;
    if (content) {
        CHECK(strlen(content) < sizeof(n->content));
        strcpy(n->content, content);
    }
}
static void reset_tree(void)
{
    memset(nodes, 0, sizeof(nodes));
    memset(vnode_pool, 0, sizeof(vnode_pool));
    node_count = 0;
    mkdir_calls = getattr_calls = setattr_calls = 0;
    last_kprintf[0] = 0;
}
static int copyout(const void *src, user_addr_t dst, size_t n)
{
    memcpy((void *)(uintptr_t)dst, src, n);
    return 0;
}
static int mkdir(proc_t p, struct mkdir_args *uap, int32_t *retval)
{
    (void)p;
    (void)retval;
    mkdir_calls++;
    const char *path = (const char *)(uintptr_t)uap->path;
    if (find_node(path) >= 0) {
        return EEXIST;
    }
    char parent[256];
    CHECK(strlen(path) < sizeof(parent));
    strcpy(parent, path);
    char *slash = strrchr(parent, '/');
    CHECK(slash != NULL);
    *slash = 0;
    int pi = find_node(parent);
    if (pi < 0) {
        return ENOENT;
    }
    if (!nodes[pi].is_dir) {
        return ENOTDIR;
    }
    CHECK(node_count < MAX_NODES);
    struct seam_node *n = &nodes[node_count++];
    strcpy(n->path, path);
    n->is_dir = 1;
    n->mode = uap->mode & 07777;
    n->uid = 0;
    n->gid = 0;
    n->content[0] = 0;
    return 0;
}
static int vnode_lookup(const char *path, int flags, vnode_t *vpp,
    vfs_context_t ctx)
{
    (void)ctx;
    if (flags != VNODE_LOOKUP_NOFOLLOW) {
        return EINVAL;
    }
    int index = find_node(path);
    if (index < 0) {
        return ENOENT;
    }
    vnode_pool[index].index = index;
    *vpp = &vnode_pool[index];
    return 0;
}
static int vnode_vtype(vnode_t vp)
{
    CHECK(vp != NULLVP && vp->index >= 0 && vp->index < node_count);
    return nodes[vp->index].is_dir ? VDIR : VREG;
}
static void vnode_put(vnode_t vp)
{
    CHECK(vp != NULLVP && vp->index >= 0 && vp->index < node_count);
}
static int vnode_getattr(vnode_t vp, struct vnode_attr *va, vfs_context_t ctx)
{
    (void)ctx;
    getattr_calls++;
    CHECK(vp != NULLVP && vp->index >= 0 && vp->index < node_count);
    const struct seam_node *n = &nodes[vp->index];
    va->va_mode = n->mode;
    va->va_uid = n->uid;
    va->va_gid = n->gid;
    return 0;
}
static int vnode_setattr(vnode_t vp, struct vnode_attr *va, vfs_context_t ctx)
{
    (void)ctx;
    setattr_calls++;
    CHECK(vp != NULLVP && vp->index >= 0 && vp->index < node_count);
    struct seam_node *n = &nodes[vp->index];
    CHECK(n->is_dir);
    n->mode = va->va_mode;
    n->uid = va->va_uid;
    n->gid = va->va_gid;
    return 0;
}
static int kprintf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(last_kprintf, sizeof(last_kprintf), fmt, ap);
    va_end(ap);
    return n;
}
'''

DRIVER = r'''
static void check_dir(const char *path, int mode, uint32_t uid, uint32_t gid)
{
    int i = find_node(path);
    CHECK(i >= 0);
    CHECK(nodes[i].is_dir);
    CHECK(nodes[i].mode == mode);
    CHECK(nodes[i].uid == uid);
    CHECK(nodes[i].gid == gid);
}
static void check_file(const char *path, uint32_t uid, uint32_t gid,
    const char *content)
{
    int i = find_node(path);
    CHECK(i >= 0);
    CHECK(!nodes[i].is_dir);
    CHECK(nodes[i].uid == uid && nodes[i].gid == gid);
    CHECK(!strcmp(nodes[i].content, content));
}
int main(void)
{
    proc_t p = (proc_t)1;
    vfs_context_t ctx = (vfs_context_t)1;
    user_addr_t scratch = (user_addr_t)(uintptr_t)scratch_mem;

    /* Existing Data: wrong 99:99 dirs, missing persona/backup dirs, live
     * keybag and manifest files, and a populated mobile/tmp. */
    reset_tree();
    add_node("/private/var", 1, 0755, 0, 0, NULL);
    add_node("/private/var/db", 1, 0755, 0, 0, NULL);
    add_node("/private/var/db/Manifest.plist", 0, 0644, 0, 0,
        "manifest-sentinel");
    add_node("/private/var/mobile", 1, 0711, 501, 501, NULL);
    add_node("/private/var/mobile/tmp", 1, 0755, 99, 99, NULL);
    add_node("/private/var/mobile/tmp/keep-me", 0, 0600, 501, 501,
        "tmp-sentinel");
    add_node("/private/var/keybags", 1, 0755, 99, 99, NULL);
    add_node("/private/var/keybags/systembag.kb", 0, 0600, 0, 0,
        "keybag-sentinel");
    int before = node_count;
    gta4l_persona_data_prepare(p, scratch, ctx);
    CHECK(!strcmp(last_kprintf,
        "GTA4L-PERSONA-DATA: ok=4 changed=2 failed=0 error=0\n"));
    CHECK(node_count == before + 2);
    check_dir("/private/var/PersonaVolumes", 0755, 0, 0);
    check_dir("/private/var/keybags", 0755, 0, 0);
    check_dir("/private/var/keybags/backup", 0755, 0, 0);
    check_dir("/private/var/mobile/tmp", 0755, 501, 501);
    check_file("/private/var/keybags/systembag.kb", 0, 0, "keybag-sentinel");
    check_file("/private/var/mobile/tmp/keep-me", 501, 501, "tmp-sentinel");
    check_file("/private/var/db/Manifest.plist", 0, 0, "manifest-sentinel");

    /* Second call must be a no-op: same tree, no setattr. */
    int count_after = node_count;
    setattr_calls = 0;
    mkdir_calls = 0;
    gta4l_persona_data_prepare(p, scratch, ctx);
    CHECK(!strcmp(last_kprintf,
        "GTA4L-PERSONA-DATA: ok=4 changed=0 failed=0 error=0\n"));
    CHECK(node_count == count_after);
    CHECK(mkdir_calls == 4);
    CHECK(setattr_calls == 0);
    check_dir("/private/var/PersonaVolumes", 0755, 0, 0);
    check_dir("/private/var/keybags", 0755, 0, 0);
    check_dir("/private/var/keybags/backup", 0755, 0, 0);
    check_dir("/private/var/mobile/tmp", 0755, 501, 501);
    check_file("/private/var/keybags/systembag.kb", 0, 0, "keybag-sentinel");
    check_file("/private/var/mobile/tmp/keep-me", 501, 501, "tmp-sentinel");
    check_file("/private/var/db/Manifest.plist", 0, 0, "manifest-sentinel");

    /* Fresh Data skeleton: all four dirs are created, mobile/tmp gets mobile
     * ownership, and the second run is again a no-op. */
    reset_tree();
    add_node("/private/var", 1, 0755, 0, 0, NULL);
    add_node("/private/var/mobile", 1, 0711, 501, 501, NULL);
    gta4l_persona_data_prepare(p, scratch, ctx);
    CHECK(!strcmp(last_kprintf,
        "GTA4L-PERSONA-DATA: ok=4 changed=1 failed=0 error=0\n"));
    check_dir("/private/var/PersonaVolumes", 0755, 0, 0);
    check_dir("/private/var/keybags", 0755, 0, 0);
    check_dir("/private/var/keybags/backup", 0755, 0, 0);
    check_dir("/private/var/mobile/tmp", 0755, 501, 501);
    int fresh_count = node_count;
    setattr_calls = 0;
    gta4l_persona_data_prepare(p, scratch, ctx);
    CHECK(!strcmp(last_kprintf,
        "GTA4L-PERSONA-DATA: ok=4 changed=0 failed=0 error=0\n"));
    CHECK(node_count == fresh_count);
    CHECK(setattr_calls == 0);

    /* A non-directory at a required path is refused and preserved. */
    reset_tree();
    add_node("/private/var", 1, 0755, 0, 0, NULL);
    add_node("/private/var/mobile", 1, 0711, 501, 501, NULL);
    add_node("/private/var/PersonaVolumes", 0, 0644, 0, 0, "file-sentinel");
    add_node("/private/var/keybags", 1, 0755, 0, 0, NULL);
    gta4l_persona_data_prepare(p, scratch, ctx);
    CHECK(!strcmp(last_kprintf,
        "GTA4L-PERSONA-DATA: ok=3 changed=1 failed=1 error=20\n"));
    check_file("/private/var/PersonaVolumes", 0, 0, "file-sentinel");
    check_dir("/private/var/keybags/backup", 0755, 0, 0);
    check_dir("/private/var/mobile/tmp", 0755, 501, 501);
    return 0;
}
'''


def extract_function(text, header):
    start = text.index(header)
    brace = text.index('{', start)
    depth = 0
    for index in range(brace, len(text)):
        if text[index] == '{':
            depth += 1
        elif text[index] == '}':
            depth -= 1
            if depth == 0:
                return text[start:index + 1]
    raise SystemExit(f'unterminated helper: {header}')


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('--require', action='store_true')
    args = parser.parse_args()
    paths = [PATCH, *SERIES18, SERIES17, PREFLASH]
    for path in paths:
        if not path.is_file():
            if args.require:
                raise SystemExit(f'missing input: {path}')
            print('SKIP: missing input ' + str(path))
            return
    patch = PATCH.read_text()
    added = '\n'.join(line[1:] for line in patch.splitlines()
                      if line.startswith('+') and not line.startswith('+++'))
    for needle in (
            'gta4l_persona_data_dir', 'gta4l_persona_data_prepare',
            '"/private/var/PersonaVolumes", 0755, 0, 0',
            '"/private/var/keybags", 0755, 0, 0',
            '"/private/var/keybags/backup", 0755, 0, 0',
            '"/private/var/mobile/tmp", 0755, 501, 501',
            'VNODE_LOOKUP_NOFOLLOW', 'vnode_vtype(vp) != VDIR',
            'vnode_getattr', 'vnode_setattr', 'GTA4L-PERSONA-DATA:',
            'if (!error) gta4l_persona_data_prepare(p, scratch, vfs_context_current());'):
        assert needle in added, needle
    assert 'if (!error) native_staged_apps_prepare(p, scratch, data_mount);' in patch
    for forbidden in ('unlink', 'rename', 'vnode_open', 'vn_rdwr', 'panic(',
                      'mount(', 'Sandbox', 'entitlement'):
        assert forbidden not in added, forbidden
    assert not any(line.startswith('-') and not line.startswith('---')
                   for line in patch.splitlines())
    strings = SERIES17.read_text()
    assert 'gta4l-persona-data.patch' not in strings
    entry = 'device:patches/xnu-11417/gta4l-persona-data.patch'
    for series in SERIES18:
        lines = [line.strip() for line in series.read_text().splitlines()
                 if line.strip() and not line.lstrip().startswith('#')]
        assert lines.count(entry) == 1, series.name
        union = lines.index('device:patches/xnu-11417/gta4l-union-one-volume.patch')
        dp = lines.index('device:patches/xnu-11417/gta4l-dp-class-d.patch')
        jail = lines.index('device:patches/xnu-11417/gta4l-jailbreak-addon.patch')
        index = lines.index(entry)
        assert index == union + 1 and index < dp < jail, series.name
    assert 'test-gta4l-persona-data.py' in PREFLASH.read_text()

    dir_body = extract_function(added, 'static int\ngta4l_persona_data_dir')
    prep_body = extract_function(
        added, 'static void\ngta4l_persona_data_prepare')
    compiler = shlex.split(os.environ.get('CC', 'cc'))
    with tempfile.TemporaryDirectory(prefix='gta4l-persona-data-') as work:
        work = Path(work)
        source = work / 'harness.c'
        executable = work / 'harness'
        source.write_text(SEAM + '\n' + dir_body + '\n' + prep_body + '\n' +
                          DRIVER)
        build = subprocess.run(
            compiler + ['-std=c11', '-Wall', '-Wextra', '-Werror',
                        str(source), '-o', str(executable)],
            capture_output=True, text=True, timeout=60)
        if build.returncode:
            raise SystemExit('persona data seam compile failed:\n' +
                             build.stdout + build.stderr)
        run = subprocess.run([str(executable)], capture_output=True, text=True,
                             timeout=10)
        if run.returncode:
            raise SystemExit('persona data seam failed:\n' +
                             run.stdout + run.stderr)
    print('PASS persona Data provisioning: PersonaVolumes, keybags/backup, '
          'keybags 0:0 0755, mobile/tmp 501:501 0755, idempotent, keybag and '
          'manifest preserved; 18-only series entries before jailbreak')


if __name__ == '__main__':
    main()
