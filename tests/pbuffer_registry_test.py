#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 VERHILLE Arnaud
"""Exerce le registre réel de pbuffers ; doubles mémoire/verrou, sans noyau Tiger.

La sonde invitée reste nécessaire pour éprouver les mappings IOKit réels.
"""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def method(source, name):
    start = source.index(name)
    start = source.rfind('\n', 0, start) + 1
    brace = source.index('{', start)
    depth = 1
    end = brace + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


class RegistryTest(unittest.TestCase):
    @unittest.skipUnless(shutil.which('c++'), 'compilateur C++ absent')
    def test_owner_alias_resize_quota_and_task_isolation(self):
        source = (ROOT / 'kext/POMPPCGPU/POMPPCGPU.cpp').read_text()
        methods = '\n'.join(method(source, 'POMPPCAccelerator::' + name)
                            for name in ('publishPBuffer', 'lookupPBuffer', 'releasePBuffer'))
        prefix = r'''
#include <cassert>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <cstdio>
using UInt32 = uint32_t;
using IOByteCount = uint32_t;
using IOReturn = int;
using task_t = void *;
using IOLock = std::mutex;
static void IOLockLock(IOLock *l) { l->lock(); }
static void IOLockUnlock(IOLock *l) { l->unlock(); }
enum { kIOReturnSuccess, kIOReturnNoMemory, kIOReturnExclusiveAccess,
       kIOReturnNoResources, kIOReturnNotReady };
static unsigned alive;
struct IOMemoryDescriptor {
    unsigned refs = 1;
    UInt32 length;
    explicit IOMemoryDescriptor(UInt32 n): length(n) { alive++; }
    void retain() { ++refs; }
    void release() { assert(refs); if (!--refs) { --alive; delete this; } }
    IOByteCount getLength() { return length; }
};
class POMPPCAccelerator {
public:
    IOReturn publishPBuffer(void *, task_t, UInt32, IOMemoryDescriptor *, UInt32, UInt32, int *);
    IOReturn lookupPBuffer(task_t, UInt32, IOMemoryDescriptor **, UInt32 *, UInt32 *, int *);
    void releasePBuffer(void *, int);
    IOLock *lock() { return &mutex; }
    struct PBuffer {
        void *owner;
        task_t task;
        UInt32 sid, refs, width, height;
        IOMemoryDescriptor *memory;
    };
    enum { kPBufferSlots = 64 };
    PBuffer fPBuffers[kPBufferSlots] = {};
    UInt32 fPBufferBytes = 0;
    IOLock mutex;
};
'''
        main = r'''
int main() {
    POMPPCAccelerator a;
    int owner1, owner2, reader, task1, task2, slot1, slot2, alias, missing = -1;
    UInt32 w = 0, h = 0;
    IOMemoryDescriptor *read = nullptr;
    auto *old = new IOMemoryDescriptor(4096);
    assert(a.publishPBuffer(&owner1, &task1, 23, old, 13, 7, &slot1) == 0);
    assert(a.lookupPBuffer(&task2, 23, &read, &w, &h, &missing) == kIOReturnNotReady);
    assert(!read && missing == -1);
    assert(a.publishPBuffer(&owner2, &task1, 23, old, 13, 7, &missing) == kIOReturnExclusiveAccess);
    assert(a.lookupPBuffer(&task1, 23, &read, &w, &h, &alias) == 0);
    assert(read == old && w == 13 && h == 7 && alias == slot1);
    auto *fresh = new IOMemoryDescriptor(8192);
    assert(a.publishPBuffer(&owner1, &task1, 23, fresh, 17, 9, &slot2) == 0);
    assert(slot2 != slot1 && a.fPBufferBytes == 12288);
    a.releasePBuffer(&owner1, slot1); old->release();
    assert(read->getLength() == 4096 && alive == 2);
    IOMemoryDescriptor *read2 = nullptr;
    int alias2;
    assert(a.lookupPBuffer(&task1, 23, &read2, &w, &h, &alias2) == 0);
    assert(read2 == fresh && w == 17 && h == 9);
    a.releasePBuffer(&owner1, slot2); fresh->release();
    IOMemoryDescriptor *no = nullptr;
    assert(a.lookupPBuffer(&task1, 23, &no, &w, &h, &missing) == kIOReturnNotReady);
    assert(read2->getLength() == 8192 && a.fPBufferBytes == 12288);
    a.releasePBuffer(&reader, alias); read->release();
    assert(alive == 1 && a.fPBufferBytes == 8192);
    a.releasePBuffer(&reader, alias2); read2->release();
    assert(alive == 0 && a.fPBufferBytes == 0);

    // Les générations orphelines retenues comptent dans le quota.
    old = new IOMemoryDescriptor(64u << 20);
    fresh = new IOMemoryDescriptor(64u << 20);
    auto *extra = new IOMemoryDescriptor(4096);
    assert(a.publishPBuffer(&owner1, &task1, 23, old, 4096, 4096, &slot1) == 0);
    assert(a.lookupPBuffer(&task1, 23, &read, &w, &h, &alias) == 0);
    assert(a.publishPBuffer(&owner1, &task1, 23, fresh, 4096, 4096, &slot2) == 0);
    a.releasePBuffer(&owner1, slot1); old->release();
    assert(a.fPBufferBytes == (128u << 20));
    assert(a.publishPBuffer(&owner2, &task1, 24, extra, 1, 1, &missing) == kIOReturnNoResources);
    a.releasePBuffer(&reader, alias); read->release();
    assert(a.publishPBuffer(&owner2, &task1, 24, extra, 1, 1, &missing) == 0);
    a.releasePBuffer(&owner2, missing); extra->release();
    a.releasePBuffer(&owner1, slot2); fresh->release();
    assert(alive == 0 && a.fPBufferBytes == 0);

    // Table saturée, puis réutilisation uniquement après la dernière référence.
    IOMemoryDescriptor *mem[65]; int slots[65], owners[65];
    for (unsigned i = 0; i < 65; ++i) {
        mem[i] = new IOMemoryDescriptor(4096);
        assert(a.publishPBuffer(&owners[i], &task1, i, mem[i], 1, 1, &slots[i]) ==
               (i < 64 ? kIOReturnSuccess : kIOReturnNoResources));
    }
    mem[64]->release();
    for (unsigned i = 0; i < 64; ++i) {
        a.releasePBuffer(&owners[i], slots[i]); mem[i]->release();
    }
    assert(alive == 0 && a.fPBufferBytes == 0);
    puts("registre pbuffer : propriétaire/alias/resize/quotas/tâche OK");
}
'''
        with tempfile.TemporaryDirectory(prefix='pom-pbuffer-registry-') as tmp:
            src = Path(tmp) / 'test.cpp'
            binary = Path(tmp) / 'test'
            src.write_text(prefix + methods + main)
            subprocess.run(['c++', '-std=c++11', '-Wall', '-Wextra', '-pthread',
                            str(src), '-o', str(binary)], check=True)
            subprocess.run([str(binary)], check=True)


if __name__ == '__main__':
    unittest.main()
