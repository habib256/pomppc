/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (c) 2026 VERHILLE Arnaud */
/* Sonde des mappings privés IOAccelSurface sous Tiger, sans contexte GL.
 * [B] SDK 10.4u : IOAccelSurfaceConnect.h (modes/formes), IOAccelTypes.h
 * (SurfaceInformation), IOMemoryDescriptor.h (kIOMapReadOnly).
 * [C] IOKit Tiger : signatures IOAccel* relevées dans le framework, identiques
 * à celles du plugin ; Control est la méthode scalaire 16 (2 entrées, 1 sortie).
 * gcc-4.0 -arch ppc -O1 -Wall -isysroot /Developer/SDKs/MacOSX10.4u.sdk \
 *   guest/gltest/pbuffersurfacetest.c -framework IOKit -framework CoreFoundation \
 *   -o pbuffersurfacetest
 * Ne verrouille/écrit une surface qu'APRÈS réussite de MAKE/LOOKUP privés.
 * Aucun Flush, aucune écriture du bureau. Identifiants de sonde hors des IDs
 * d'écran ; l'espace privé est de toute façon indexé par (tâche, sid).
 * Le quota d'entrées est éprouvé avec <= 65 pages, pas avec 128 Mio d'images.
 * Le quota d'octets et les générations orphelines sont couverts sur l'hôte par
 * tests/pbuffer_registry_test.py ; cette sonde prouve les mappings IOKit réels.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/graphics/IOAccelTypes.h>
#include <IOKit/graphics/IOAccelSurfaceConnect.h>
#include <mach/mach.h>
#include <mach/vm_region.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../../patches/qgpu/qgpu_abi.h"

static struct {
    IOReturn (*create)(io_service_t, UInt32, UInt32, io_connect_t *);
    IOReturn (*destroy)(io_connect_t);
    IOReturn (*shape)(io_connect_t, IOAccelDeviceRegion *, UInt32, UInt32);
    IOReturn (*read)(io_connect_t, IOAccelSurfaceInformation *, UInt32);
    IOReturn (*write)(io_connect_t, IOAccelSurfaceInformation *, UInt32);
    IOReturn (*read_end)(io_connect_t);
    IOReturn (*write_end)(io_connect_t);
} api;
static unsigned failures;
static UInt32 sid_base;
static io_service_t service;

#define CHECK(ok, label) do { \
    int pass_ = (ok); \
    printf("%s %s\n", pass_ ? "OK" : "FAIL", label); \
    if (!pass_) ++failures; \
} while (0)

static io_service_t find_service(void)
{
    CFTypeRef value;
    int version = 0;
    io_service_t s = IOServiceGetMatchingService(kIOMasterPortDefault,
                              IOServiceMatching("POMPPCAccelerator"));
    if (!s) {
        fprintf(stderr, "SERVICE POMPPCAccelerator absent\n");
        return IO_OBJECT_NULL;
    }
    value = IORegistryEntryCreateCFProperty(s, CFSTR(POMPPC_RGBA_PBUFFERS_KEY),
                                            kCFAllocatorDefault, 0);
    if (value) {
        if (CFGetTypeID(value) == CFNumberGetTypeID())
            CFNumberGetValue((CFNumberRef)value, kCFNumberIntType, &version);
        CFRelease(value);
    }
    if (version != 1) {
        fprintf(stderr, "PROPERTY %s version=%d (requis1)\n", POMPPC_RGBA_PBUFFERS_KEY, version);
        IOObjectRelease(s); return IO_OBJECT_NULL;
    }
    return s;
}

static IOReturn control(io_connect_t c, UInt32 selector, UInt32 arg, UInt32 *result)
{
    *result = 0xdeadbeef;
    return IOConnectMethodScalarIScalarO(c, kIOAccelSurfaceControl, 2, 1,
                                        selector, arg, result);
}
static int command(io_connect_t c, UInt32 selector)
{
    UInt32 result;
    IOReturn rc = control(c, selector, 0, &result);
    if (rc || result != 1)
        printf("CONTROL 0x%08lx rc=0x%08lx result=%lu\n",
               (unsigned long)selector, (unsigned long)rc, (unsigned long)result);
    return rc == kIOReturnSuccess && result == 1;
}
static io_connect_t connect_surface(io_service_t s, UInt32 sid, UInt32 mode)
{
    io_connect_t c = IO_OBJECT_NULL;
    IOReturn rc = api.create(s, sid, mode, &c);
    if (rc) {
        printf("CREATE sid=%lu rc=0x%08lx\n", (unsigned long)sid, (unsigned long)rc);
        return IO_OBJECT_NULL;
    }
    return c;
}
static void close_surface(io_connect_t *c)
{
    if (*c) {
        CHECK(api.destroy(*c) == kIOReturnSuccess, "fermeture surface");
        *c = IO_OBJECT_NULL;
    }
}
static IOReturn shape(io_connect_t c, int x, int y, int w, int h)
{
    struct { UInt32 count; IOAccelBounds bounds; IOAccelBounds rect; } region;
    memset(&region, 0, sizeof(region));
    region.count = 1;
    region.bounds.x = x; region.bounds.y = y;
    region.bounds.w = w; region.bounds.h = h;
    return api.shape(c, (IOAccelDeviceRegion *)&region,
                     kIOAccelSurfaceShapeNonBlockingBit | kIOAccelSurfaceShapeWaitEnabledBit, 0);
}
static int lock_surface(io_connect_t c, int write, int w, int h,
                         IOAccelSurfaceInformation *info)
{
    IOReturn rc;
    memset(info, 0, sizeof(*info));
    rc = write ? api.write(c, info, 0x44) : api.read(c, info, 0x44);
    printf("LOCK %s rc=0x%08lx %lux%lu stride=%lu format=%lu address=%p\n",
           write ? "RW" : "R", (unsigned long)rc,
           (unsigned long)info->width, (unsigned long)info->height,
           (unsigned long)info->rowBytes, (unsigned long)info->pixelFormat,
           (void *)info->address[0]);
    return !rc && info->address[0] && info->width == (UInt32)w &&
           info->height == (UInt32)h && info->rowBytes == (UInt32)w * 4 &&
           info->pixelFormat == kIOAccelSurfaceModeColorDepth8888;
}
static unsigned char pattern(unsigned x, unsigned y, unsigned k, unsigned seed)
{
    return (unsigned char)(seed + x * 17 + y * 31 + k * 53);
}
static void paint(const IOAccelSurfaceInformation *info, unsigned seed)
{
    unsigned x, y, k;
    unsigned char *p = (unsigned char *)info->address[0];
    for (y = 0; y < info->height; ++y) for (x = 0; x < info->width; ++x)
        for (k = 0; k < 4; ++k)
            p[y * info->rowBytes + x * 4 + k] = pattern(x, y, k, seed);
}
static int pixels(const IOAccelSurfaceInformation *info, unsigned seed, int zero)
{
    unsigned x, y, k;
    const unsigned char *p = (const unsigned char *)info->address[0];
    for (y = 0; y < info->height; ++y) for (x = 0; x < info->width; ++x)
        for (k = 0; k < 4; ++k)
            if (p[y * info->rowBytes + x * 4 + k] != (zero ? 0 : pattern(x, y, k, seed)))
                return 0;
    return 1;
}
static int read_only(const IOAccelSurfaceInformation *info)
{
    vm_address_t address = info->address[0];
    vm_size_t size = 0;
    vm_region_basic_info_data_t region;
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT;
    mach_port_t object = MACH_PORT_NULL;
    kern_return_t rc = vm_region(mach_task_self(), &address, &size, VM_REGION_BASIC_INFO,
                                 (vm_region_info_t)&region, &count, &object);
    if (object) mach_port_deallocate(mach_task_self(), object);
    return !rc && address <= info->address[0] &&
           info->address[0] - address < size && (region.protection & VM_PROT_READ) &&
           !(region.protection & VM_PROT_WRITE);
}

static void lifecycle(void)
{
    io_connect_t owner = 0, alias = 0, alias2 = 0, duplicate = 0, absent = 0;
    IOAccelSurfaceInformation a, b, fresh, dead;
    UInt32 result;
    IOReturn rc;
    pid_t pid;
    int status;
    owner = connect_surface(service, sid_base, 0x24);
    if (!owner) { CHECK(0, "creation proprietaire"); goto done; }
    {
        io_service_t actual = IO_OBJECT_NULL;
        rc = IOConnectGetService(owner, &actual);
        CHECK(rc == kIOReturnSuccess && actual && IOObjectIsEqualTo(actual, service),
              "IOConnectGetService rend le nub proprietaire attendu");
        if (actual) IOObjectRelease(actual);
    }
    CHECK(shape(owner, 0, 0, 13, 7) == 0, "forme proprietaire 13x7");
    if (!command(owner, POMPPC_SURFACE_MAKE_RGBA8)) {
        CHECK(0, "MAKE initial"); goto done;
    }
    if (!lock_surface(owner, 1, 13, 7, &a)) { CHECK(0, "mapping proprietaire"); goto done; }
    CHECK(pixels(&a, 0, 1), "pages privees initialisees a zero");
    paint(&a, 11);
    CHECK(command(owner, POMPPC_SURFACE_MAKE_RGBA8), "MAKE idempotent");
    CHECK(pixels(&a, 11, 0), "MAKE idempotent conserve les pixels");
    alias = connect_surface(service, sid_base, 4);
    if (!alias || !command(alias, POMPPC_SURFACE_LOOKUP_RGBA8) ||
        !lock_surface(alias, 0, 13, 7, &b)) { CHECK(0, "alias initial"); goto done; }
    CHECK(pixels(&b, 11, 0), "alias voit ecriture sous WriteLock proprietaire");
    CHECK(read_only(&b), "mapping alias protege en lecture seule");
    CHECK(api.read_end(alias) == 0 && api.write_end(owner) == 0, "deverrouillage alias/proprietaire");

    /* Le fils ouvre son propre client (owningTask distinct), sans fermer les
       ports herites du pere. Aucun acces a un pointeur prive du pere. */
    fflush(NULL);
    pid = fork();
    if (pid == 0) {
        io_service_t child_service = find_service();
        io_connect_t child = child_service ? connect_surface(child_service, sid_base, 4) : 0;
        UInt32 child_result;
        int ok = child && control(child, POMPPC_SURFACE_LOOKUP_RGBA8, 0, &child_result)
                          == kIOReturnNotReady;
        if (child) api.destroy(child);
        if (child_service) IOObjectRelease(child_service);
        _exit(ok ? 0 : 1);
    }
    status = -1;
    CHECK(pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "LOOKUP meme sid depuis autre tache refuse");
    duplicate = connect_surface(service, sid_base, 0x24);
    if (!duplicate) { CHECK(0, "creation second proprietaire"); goto done; }
    CHECK(shape(duplicate, 0, 0, 13, 7) == 0, "forme second proprietaire");
    rc = control(duplicate, POMPPC_SURFACE_MAKE_RGBA8, 0, &result);
    CHECK(rc == kIOReturnExclusiveAccess, "double proprietaire meme sid refuse");
    close_surface(&duplicate);

    CHECK(shape(owner, 0, 0, 17, 9) == 0, "redimensionnement proprietaire 17x9");
    if (!lock_surface(owner, 1, 17, 9, &fresh)) { CHECK(0, "nouvelle generation"); goto done; }
    CHECK(pixels(&fresh, 0, 1), "nouvelle generation initialisee a zero");
    paint(&fresh, 93);
    CHECK(api.write_end(owner) == 0, "deverrouillage nouvelle generation");
    CHECK(pixels(&b, 11, 0), "ancien alias reste lisible apres resize");
    alias2 = connect_surface(service, sid_base, 4);
    if (!alias2 || !command(alias2, POMPPC_SURFACE_LOOKUP_RGBA8) ||
        !lock_surface(alias2, 0, 17, 9, &fresh)) { CHECK(0, "alias nouvelle generation"); goto done; }
    CHECK(pixels(&fresh, 93, 0), "nouvel alias voit nouvelle generation");
    CHECK(api.read_end(alias2) == 0, "deverrouillage nouvel alias");
    close_surface(&owner);
    CHECK(pixels(&b, 11, 0) && pixels(&fresh, 93, 0), "deux aliases survivent fermeture proprietaire");
    absent = connect_surface(service, sid_base, 4);
    if (!absent) { CHECK(0, "creation alias apres fermeture"); goto done; }
    CHECK(control(absent, POMPPC_SURFACE_LOOKUP_RGBA8, 0, &result) == kIOReturnNotReady,
          "LOOKUP apres fermeture proprietaire refuse");
    memset(&dead, 0, sizeof(dead));
    CHECK(api.read(absent, &dead, 0x44) == kIOReturnNotReady,
          "LOOKUP rate ne rend jamais le scanout au Lock");
    /* Les deux anciens aliases conservent leurs generations pendant la
       recreation du meme identifiant : aucun pointeur perime reutilise. */
    owner = connect_surface(service, sid_base, 0x24);
    if (!owner || shape(owner, 0, 0, 5, 3) || !command(owner, POMPPC_SURFACE_MAKE_RGBA8) ||
        !lock_surface(owner, 1, 5, 3, &a)) { CHECK(0, "recreation meme sid"); goto done; }
    CHECK(pixels(&a, 0, 1), "sid recree ne reprend pas ancienne memoire");
    paint(&a, 201);
    CHECK(pixels(&b, 11, 0) && pixels(&fresh, 93, 0), "sid recree isole des aliases anciens");
    CHECK(api.write_end(owner) == 0, "deverrouillage sid recree");
 done:
    close_surface(&absent); close_surface(&duplicate);
    close_surface(&alias2); close_surface(&alias); close_surface(&owner);
}

static void bounds_and_slots(void)
{
    static const int invalid[][4] = {{0, 0, 0, 7}, {0, 0, -1, 7},
        {0, 0, 4097, 1}, {0, 0, 1, 4097}, {1, 0, 13, 7}, {0, -1, 13, 7}};
    io_connect_t c = 0, slots[65];
    UInt32 result;
    unsigned i, made = 0;
    int saturated = 0;
    memset(slots, 0, sizeof(slots));
    c = connect_surface(service, sid_base + 1, 0x24);
    if (!c) { CHECK(0, "surface bornes"); return; }
    for (i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        CHECK(shape(c, invalid[i][0], invalid[i][1], invalid[i][2], invalid[i][3]) == 0,
              "forme de diagnostic acceptee avant MAKE");
        CHECK(control(c, POMPPC_SURFACE_MAKE_RGBA8, 0, &result) == kIOReturnBadArgument,
              "MAKE refuse dimensions/origine invalides");
    }
    CHECK(shape(c, 0, 0, 13, 7) == 0, "forme valide pour argument Control");
    CHECK(control(c, POMPPC_SURFACE_MAKE_RGBA8, 1, &result) == kIOReturnBadArgument,
          "MAKE refuse argument non nul");
    close_surface(&c);
    c = connect_surface(service, sid_base + 1, 0x23);
    if (!c) { CHECK(0, "surface format1555"); return; }
    CHECK(shape(c, 0, 0, 13, 7) == 0, "forme format1555");
    CHECK(control(c, POMPPC_SURFACE_MAKE_RGBA8, 0, &result) == kIOReturnBadArgument,
          "MAKE refuse format autre que8888");
    close_surface(&c);
    for (i = 0; i < 65; ++i) {
        IOReturn rc;
        slots[i] = connect_surface(service, sid_base + 10 + i, 0x24);
        if (!slots[i] || shape(slots[i], 0, 0, 1, 1)) { CHECK(0, "preparation quota entrees"); break; }
        rc = control(slots[i], POMPPC_SURFACE_MAKE_RGBA8, 0, &result);
        if (rc == kIOReturnNoResources) { saturated = 1; break; }
        if (rc || result != 1) { CHECK(0, "MAKE sous quota entrees"); break; }
        made++;
    }
    printf("QUOTA entrees : %u pages allouees, saturation=%d\n", made, saturated);
    CHECK(saturated && made > 0 && made <= 64, "quota entrees borne sans grosses allocations");
    for (i = 0; i < 65; ++i) close_surface(&slots[i]);
    c = connect_surface(service, sid_base + 1, 0x24);
    CHECK(c && !shape(c, 0, 0, 1, 1) && command(c, POMPPC_SURFACE_MAKE_RGBA8),
          "quota rendu apres fermeture de tous les clients");
    close_surface(&c);
}

int main(void)
{
    setbuf(stdout, NULL);
    api.create = dlsym(RTLD_DEFAULT, "IOAccelCreateSurface");
    api.destroy = dlsym(RTLD_DEFAULT, "IOAccelDestroySurface");
    /* [C] IOKit 10.4.11 exporte FramebufferShape, pas SetSurfaceShape. */
    api.shape = dlsym(RTLD_DEFAULT, "IOAccelSetSurfaceFramebufferShape");
    api.read = dlsym(RTLD_DEFAULT, "IOAccelReadLockSurface");
    api.write = dlsym(RTLD_DEFAULT, "IOAccelWriteLockSurface");
    api.read_end = dlsym(RTLD_DEFAULT, "IOAccelReadUnlockSurface");
    api.write_end = dlsym(RTLD_DEFAULT, "IOAccelWriteUnlockSurface");
    printf("API create=%p destroy=%p framebufferShape=%p read=%p write=%p readUnlock=%p writeUnlock=%p\n",
           api.create, api.destroy, api.shape, api.read, api.write, api.read_end, api.write_end);
    if (!api.create || !api.destroy || !api.shape || !api.read || !api.write ||
        !api.read_end || !api.write_end || !(service = find_service())) {
        fprintf(stderr, "API surfaces ou POMPPCRGBAPBuffers=1 absent\n");
        return 2;
    }
    sid_base = 0x50420000UL + ((UInt32)getpid() & 0x7fff) * 128;
    lifecycle();
    bounds_and_slots();
    IOObjectRelease(service);
    printf("RESULT pbuffersurfacetest : %u echec(s)\n", failures);
    return failures ? 1 : 0;
}
