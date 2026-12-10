#include "Hardware/DiscreteGpu/DiscreteGpuPower.hpp"
#include "Hardware/Rembrandt/PciIdentity.hpp"
#include "Diagnostics/KernelLog.hpp"
#include <Headers/kern_util.hpp>
#include <IOKit/IOLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOService.h>
#include <IOKit/acpi/IOACPIPlatformDevice.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/thread.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSString.h>
#include <sys/errno.h>
#include <sys/sysctl.h>

namespace {

// Minimal ACPICA ABI (64-bit). Layouts match ACPICA's ACPI_BUFFER / ACPI_OBJECT.
using AcpiStatus = uint32_t;
using AcpiHandle = void *;
constexpr AcpiStatus acpiOk = 0;
constexpr uint32_t acpiTypeString = 2, acpiTypePackage = 4, acpiTypePower = 7, acpiTypeMethod = 8;
constexpr uint32_t acpiTypeDevice = 6, acpiTypeLocalReference = 0x14;
constexpr uint32_t acpiFullPathname = 0;
const AcpiHandle acpiRootObject = reinterpret_cast<AcpiHandle>(~static_cast<uintptr_t>(0));

struct AcpiBuffer {
    uint64_t length;
    void *pointer;
};

union AcpiObject {
    uint32_t type;
    struct { uint32_t type; uint32_t reserved; uint64_t value; } integer;
    struct { uint32_t type; uint32_t length; const char *pointer; } string;
    struct { uint32_t type; uint32_t count; AcpiObject *elements; } package;
    struct { uint32_t type; uint32_t actualType; AcpiHandle handle; } reference;
    uint8_t storage[24];
};
static_assert(sizeof(AcpiObject) == 24, "ACPI_OBJECT layout");

using AcpiWalkCallback = AcpiStatus (*)(AcpiHandle, uint32_t, void *, void **);

struct AcpiFunctions {
    AcpiStatus (*getHandle)(AcpiHandle, const char *, AcpiHandle *);
    AcpiStatus (*evaluateObject)(AcpiHandle, const char *, void *, AcpiBuffer *);
    AcpiStatus (*getName)(AcpiHandle, uint32_t, AcpiBuffer *);
    AcpiStatus (*getType)(AcpiHandle, uint32_t *);
    AcpiStatus (*getParent)(AcpiHandle, AcpiHandle *);
    AcpiStatus (*walkNamespace)(uint32_t, AcpiHandle, uint32_t, AcpiWalkCallback, AcpiWalkCallback, void *, void **);
};

AcpiFunctions acpi;
bool acpiReady;

constexpr uint32_t maxResources = 16;
constexpr uint32_t maxFunctions = 32;
constexpr const char *ejectableKey = "IOPCIEjectable";

struct GpuBranch {
    IOPCIDevice *rootPort;
    AcpiHandle rootHandle;
    uint32_t functions[maxFunctions];
    uint32_t functionCount;
    AcpiHandle offResources[maxResources];
    uint32_t offCount;
    AcpiHandle onResources[maxResources];
    uint32_t onCount;
};

IOLock *stateLock;
bool busy;
bool branchFound;
int32_t desiredPower = -1;
GpuBranch branch;
IONotifier *powerNotifier;

// ---------------------------------------------------------------- ACPI helpers

const char *describeHandle(AcpiHandle handle, char *name, size_t size) {
    AcpiBuffer buffer {size, name};
    if (!handle || acpi.getName(handle, acpiFullPathname, &buffer) != acpiOk) snprintf(name, size, "<unknown>");
    return name;
}

bool isAcpiDescendant(AcpiHandle object, AcpiHandle ancestor) {
    AcpiHandle current = object;
    for (uint32_t depth = 0; depth < 64 && current; ++depth) {
        if (current == ancestor) return true;
        AcpiHandle parent = nullptr;
        if (acpi.getParent(current, &parent) != acpiOk) return false;
        current = parent;
    }
    return false;
}

int32_t readResourceState(AcpiHandle resource) {
    alignas(8) uint8_t storage[sizeof(AcpiObject)] {};
    AcpiBuffer buffer {sizeof(storage), storage};
    if (acpi.evaluateObject(resource, "_STA", nullptr, &buffer) != acpiOk) return -1;
    auto result = reinterpret_cast<const AcpiObject *>(storage);
    return result->type == 1 ? static_cast<int32_t>(result->integer.value & 1) : -1;
}

bool hasMethod(AcpiHandle device, const char *name) {
    AcpiHandle object = nullptr;
    uint32_t type = 0;
    return acpi.getHandle(device, name, &object) == acpiOk && acpi.getType(object, &type) == acpiOk &&
        type == acpiTypeMethod;
}

// Reads the power resources listed in a _PRx object. With packagesOnly, objects that are methods are not
// evaluated (used when scanning unrelated devices, so no foreign AML runs).
uint32_t readPowerResources(AcpiHandle device, const char *name, AcpiHandle *out, uint32_t capacity, bool packagesOnly) {
    AcpiHandle object = nullptr;
    uint32_t type = 0;
    if (acpi.getHandle(device, name, &object) != acpiOk || acpi.getType(object, &type) != acpiOk) return 0;
    if (type != acpiTypePackage && (packagesOnly || type != acpiTypeMethod)) return 0;
    alignas(8) uint8_t storage[2048] {};
    AcpiBuffer buffer {sizeof(storage), storage};
    if (acpi.evaluateObject(object, nullptr, nullptr, &buffer) != acpiOk) return 0;
    auto result = reinterpret_cast<const AcpiObject *>(storage);
    if (result->type != acpiTypePackage || !result->package.elements) return 0;
    uint32_t count = 0;
    for (uint32_t i = 0; i < result->package.count && count < capacity; ++i) {
        const AcpiObject &element = result->package.elements[i];
        AcpiHandle resource = nullptr;
        if (element.type == acpiTypeLocalReference) resource = element.reference.handle;
        else if (element.type == acpiTypeString && element.string.pointer &&
                 acpi.getHandle(device, element.string.pointer, &resource) != acpiOk) resource = nullptr;
        uint32_t resourceType = 0;
        if (resource && acpi.getType(resource, &resourceType) == acpiOk && resourceType == acpiTypePower)
            out[count++] = resource;
    }
    return count;
}

void appendUnique(AcpiHandle *list, uint32_t &count, AcpiHandle resource) {
    for (uint32_t i = 0; i < count; ++i) if (list[i] == resource) return;
    if (count < maxResources) list[count++] = resource;
}

struct ResourceWalk {
    GpuBranch *branch;
    bool forOff;
};

AcpiStatus collectOnPreOrder(AcpiHandle object, uint32_t, void *context, void **) {
    auto walk = static_cast<ResourceWalk *>(context);
    AcpiHandle list[maxResources];
    uint32_t count = readPowerResources(object, "_PR0", list, maxResources, false);
    if (!count) count = readPowerResources(object, "_PR3", list, maxResources, false);
    for (uint32_t i = 0; i < count; ++i) appendUnique(walk->branch->onResources, walk->branch->onCount, list[i]);
    return acpiOk;
}

AcpiStatus collectOffPostOrder(AcpiHandle object, uint32_t, void *context, void **) {
    auto walk = static_cast<ResourceWalk *>(context);
    AcpiHandle list[maxResources];
    uint32_t count = readPowerResources(object, "_PR3", list, maxResources, false);
    for (uint32_t i = count; i > 0; --i) appendUnique(walk->branch->offResources, walk->branch->offCount, list[i - 1]);
    return acpiOk;
}

struct ShareScan {
    AcpiHandle root;
    AcpiHandle candidate;
    bool shared;
};

AcpiStatus scanForSharing(AcpiHandle object, uint32_t, void *context, void **) {
    auto scan = static_cast<ShareScan *>(context);
    if (scan->shared || isAcpiDescendant(object, scan->root)) return acpiOk;
    const char *names[] {"_PR0", "_PR2", "_PR3"};
    for (auto name : names) {
        AcpiHandle list[maxResources];
        uint32_t count = readPowerResources(object, name, list, maxResources, true);
        for (uint32_t i = 0; i < count; ++i) if (list[i] == scan->candidate) scan->shared = true;
    }
    return acpiOk;
}

AcpiStatus evaluatePs3PostOrder(AcpiHandle object, uint32_t, void *context, void **) {
    if (object != context && hasMethod(object, "_PS3")) {
        char name[128];
        AcpiStatus status = acpi.evaluateObject(object, "_PS3", nullptr, nullptr);
        KernelLog::logInfo(KernelLog::Category::Hardware, "dGPU", "power off", "%s._PS3 status=0x%x",
                           describeHandle(object, name, sizeof(name)), status);
    }
    return acpiOk;
}

// ---------------------------------------------------------------- PCI helpers

uint32_t makeAddress(uint32_t bus, uint32_t device, uint32_t function) {
    return bus << 16 | device << 11 | function << 8;
}

IOPCIAddressSpace toSpace(uint32_t address) {
    IOPCIAddressSpace space {};
    space.bits = address;
    return space;
}

uint32_t read32(IOPCIDevice *via, uint32_t address, uint8_t offset) {
    return via->configRead32(toSpace(address), offset);
}

uint16_t read16(IOPCIDevice *via, uint32_t address, uint8_t offset) {
    return via->configRead16(toSpace(address), offset);
}

uint8_t read8(IOPCIDevice *via, uint32_t address, uint8_t offset) {
    return via->configRead8(toSpace(address), offset);
}

bool isBelow(IOService *service, IOService *ancestor) {
    for (auto current = service ? service->getProvider() : nullptr; current; current = current->getProvider())
        if (current == ancestor) return true;
    return false;
}

AcpiHandle copyAcpiHandle(IORegistryEntry *device) {
    auto path = OSDynamicCast(OSString, device->getProperty("acpi-path"));
    if (!path) return nullptr;
    auto entry = IORegistryEntry::fromPath(path->getCStringNoCopy());
    auto acpiDevice = OSDynamicCast(IOACPIPlatformDevice, entry);
    AcpiHandle handle = acpiDevice ? acpiDevice->getDeviceHandle() : nullptr;
    OSSafeReleaseNULL(entry);
    return handle;
}

// Accepts a root port only if everything below it belongs to one GPU: display function(s) plus that vendor's
// HDMI audio, internal switch ports and USB-C/UCSI companions. Anything else (USB host, PSP, audio
// co-processors on an APU's internal bridge) disqualifies the port.
bool isPcieRootPort(IOPCIDevice *device) {
    UInt8 offset = 0;
    if (!device->findPCICapability(kIOPCIPCIExpressCapability, &offset) || !offset) return false;
    return ((device->configRead16(static_cast<UInt8>(offset + 2)) >> 4) & 0xf) == 0x4;
}

bool probeBranch(IOPCIDevice *port, GpuBranch &out) {
    constexpr uint8_t busNumbersOffset = 0x18;
    uint32_t buses = port->configRead32(busNumbersOffset);
    uint32_t secondary = (buses >> 8) & 0xff, subordinate = (buses >> 16) & 0xff;
    if (!secondary || subordinate < secondary || subordinate - secondary > 8) return false;
    uint16_t gpuVendor = 0, vendors[maxFunctions] {};
    uint32_t displays = 0;
    out.functionCount = 0;
    for (uint32_t bus = secondary; bus <= subordinate; ++bus) {
        // PCIe links are point-to-point: only device 0 exists below a port (Linux only_one_child()).
        for (uint32_t device = 0; device < 1; ++device) {
            for (uint32_t function = 0; function < 8; ++function) {
                uint32_t address = makeAddress(bus, device, function);
                uint32_t id = read32(port, address, kIOPCIConfigVendorID);
                uint16_t vendor = id & 0xffff;
                if (vendor == 0xffff || vendor == 0) {
                    if (!function) break;
                    continue;
                }
                if (out.functionCount == maxFunctions) return false;
                uint32_t classCode = read32(port, address, kIOPCIConfigRevisionID) >> 8;
                uint32_t base = classCode >> 16, sub = (classCode >> 8) & 0xff;
                if (base == 0x03) {
                    if ((gpuVendor && gpuVendor != vendor) || (vendor == 0x1002 && isRembrandtDeviceId(id >> 16))) return false;
                    gpuVendor = vendor;
                    ++displays;
                } else if (!((base == 0x04 && sub == 0x03) || (base == 0x06 && sub == 0x04) ||
                             (base == 0x0c && (sub == 0x03 || sub == 0x80)))) {
                    return false;
                }
                vendors[out.functionCount] = vendor;
                out.functions[out.functionCount++] = address;
                if (!function && !(read8(port, address, kIOPCIConfigHeaderType) & 0x80)) break;
            }
        }
    }
    if (!displays) return false;
    for (uint32_t i = 0; i < out.functionCount; ++i) if (vendors[i] != gpuVendor) return false;
    return true;
}

bool collectResources(GpuBranch &candidate) {
    candidate.offCount = candidate.onCount = 0;
    AcpiHandle rootList[maxResources];
    uint32_t rootOff = readPowerResources(candidate.rootHandle, "_PR3", rootList, maxResources, false);
    if (!rootOff) return false;
    ResourceWalk onWalk {&candidate, false};
    collectOnPreOrder(candidate.rootHandle, 0, &onWalk, nullptr);
    acpi.walkNamespace(acpiTypeDevice, candidate.rootHandle, 0xffffffff, collectOnPreOrder, nullptr, &onWalk, nullptr);
    ResourceWalk offWalk {&candidate, true};
    acpi.walkNamespace(acpiTypeDevice, candidate.rootHandle, 0xffffffff, nullptr, collectOffPostOrder, &offWalk, nullptr);
    for (uint32_t i = rootOff; i > 0; --i) appendUnique(candidate.offResources, candidate.offCount, rootList[i - 1]);
    // Never switch off a resource that a device outside the branch also depends on.
    uint32_t kept = 0;
    for (uint32_t i = 0; i < candidate.offCount; ++i) {
        ShareScan scan {candidate.rootHandle, candidate.offResources[i], false};
        acpi.walkNamespace(acpiTypeDevice, acpiRootObject, 0xffffffff, scanForSharing, nullptr, &scan, nullptr);
        char name[128];
        if (scan.shared) {
            KernelLog::logWarning(KernelLog::Category::Hardware, "dGPU", "discover", "%s is shared outside the branch; it stays on",
                                  describeHandle(candidate.offResources[i], name, sizeof(name)));
            continue;
        }
        candidate.offResources[kept++] = candidate.offResources[i];
    }
    candidate.offCount = kept;
    return kept != 0;
}

bool discoverBranch() {
    if (branchFound) return true;
    if (!acpiReady) {
        KernelLog::logWarning(KernelLog::Category::Hardware, "dGPU", "discover", "ACPICA entry points unavailable");
        return false;
    }
    auto matching = IOService::serviceMatching("IOPCIDevice");
    auto iterator = matching ? IOService::getMatchingServices(matching) : nullptr;
    OSSafeReleaseNULL(matching);
    while (auto service = iterator ? OSDynamicCast(IOPCIDevice, iterator->getNextObject()) : nullptr) {
        uint32_t classCode = service->configRead32(kIOPCIConfigRevisionID) >> 8;
        // Only a PCIe root port: the dGPU's own switch ports are bridges too (Linux also skips them).
        if (classCode != 0x060400 || !isPcieRootPort(service)) continue;
        GpuBranch candidate {};
        if (!probeBranch(service, candidate)) continue;
        candidate.rootHandle = copyAcpiHandle(service);
        char name[128];
        if (!candidate.rootHandle) {
            KernelLog::logWarning(KernelLog::Category::Hardware, "dGPU", "discover", "GPU branch below %s has no ACPI node", service->getName());
            continue;
        }
        if (!collectResources(candidate)) {
            KernelLog::logWarning(KernelLog::Category::Hardware, "dGPU", "discover", "%s has no usable _PR3 power resources",
                                  describeHandle(candidate.rootHandle, name, sizeof(name)));
            continue;
        }
        service->retain();
        candidate.rootPort = service;
        branch = candidate;
        branchFound = true;
        KernelLog::logInfo(KernelLog::Category::Hardware, "dGPU", "discover", "GPU branch at %s: %u functions, %u resources to switch off",
                           describeHandle(branch.rootHandle, name, sizeof(name)), branch.functionCount, branch.offCount);
        for (uint32_t i = 0; i < branch.offCount; ++i)
            KernelLog::logInfo(KernelLog::Category::Hardware, "dGPU", "discover", "power resource %s state=%d",
                               describeHandle(branch.offResources[i], name, sizeof(name)), readResourceState(branch.offResources[i]));
        break;
    }
    OSSafeReleaseNULL(iterator);
    if (!branchFound) KernelLog::logInfo(KernelLog::Category::Hardware, "dGPU", "discover", "No discrete GPU branch with ACPI power resources found");
    return branchFound;
}

// Collects the IOPCIDevice nubs below the root port. Returns false if a display function has a driver
// (parking the GPU first is required; tearing down a live graphics stack is not supported).
OSArray *copyBranchServices(bool &driverAttached) {
    driverAttached = false;
    auto services = OSArray::withCapacity(8);
    auto matching = IOService::serviceMatching("IOPCIDevice");
    auto iterator = matching ? IOService::getMatchingServices(matching) : nullptr;
    OSSafeReleaseNULL(matching);
    while (auto service = iterator ? OSDynamicCast(IOPCIDevice, iterator->getNextObject()) : nullptr) {
        if (service->isInactive() || !isBelow(service, branch.rootPort)) continue;
        if ((service->configRead32(kIOPCIConfigRevisionID) >> 24) == 0x03 && service->getClient()) driverAttached = true;
        if (services) services->setObject(service);
    }
    OSSafeReleaseNULL(iterator);
    return services;
}

uint32_t countActiveBranchServices() {
    bool driverAttached = false;
    auto services = copyBranchServices(driverAttached);
    uint32_t count = services ? services->getCount() : 0;
    OSSafeReleaseNULL(services);
    return count;
}

bool detachBranch() {
    bool driverAttached = false;
    auto services = copyBranchServices(driverAttached);
    if (!services) return false;
    if (driverAttached) {
        KernelLog::logError(KernelLog::Category::Hardware, "dGPU", "power off", "A graphics driver is attached to the dGPU; park it (e.g. disable-gpu) first");
        services->release();
        return false;
    }
    for (unsigned int i = 0; i < services->getCount(); ++i) {
        auto device = OSDynamicCast(IOPCIDevice, services->getObject(i));
        auto bridge = device ? device->getProvider() : nullptr;
        if (!bridge || bridge->getProvider() != branch.rootPort) continue;
        device->setProperty(ejectableKey, kOSBooleanTrue);
        IOReturn result = device->kernelRequestProbe(kIOPCIProbeOptionEject | kIOPCIProbeOptionDone);
        KernelLog::logInfo(KernelLog::Category::Hardware, "dGPU", "power off", "Eject %s result=0x%x", device->getName(), result);
    }
    services->release();
    uint32_t remaining = 0;
    for (uint32_t i = 0; i < 100 && (remaining = countActiveBranchServices()); ++i) IOSleep(100);
    if (remaining) {
        KernelLog::logError(KernelLog::Category::Hardware, "dGPU", "power off", "%u devices still attached after eject", remaining);
        return false;
    }
    branch.rootPort->waitQuiet(5ULL * 1000 * 1000 * 1000);
    return true;
}

void setFunctionD3Hot(uint32_t address) {
    IOPCIDevice *port = branch.rootPort;
    if (read16(port, address, kIOPCIConfigVendorID) == 0xffff || !(read16(port, address, kIOPCIConfigStatus) & 0x10)) return;
    uint8_t capability = read8(port, address, kIOPCIConfigCapabilitiesPtr) & 0xfc;
    for (uint32_t i = 0; i < 48 && capability >= 0x40; ++i) {
        if (read8(port, address, capability) == 0x01) {
            uint16_t control = read16(port, address, static_cast<uint8_t>(capability + 4));
            port->configWrite16(toSpace(address), static_cast<uint8_t>(capability + 4), static_cast<uint16_t>((control & ~3u) | 3u));
            return;
        }
        capability = read8(port, address, static_cast<uint8_t>(capability + 1)) & 0xfc;
    }
}

bool switchResourcesOff() {
    char name[128];
    for (uint32_t i = branch.functionCount; i > 0; --i) setFunctionD3Hot(branch.functions[i - 1]);
    IOSleep(10);
    acpi.walkNamespace(acpiTypeDevice, branch.rootHandle, 0xffffffff, nullptr, evaluatePs3PostOrder, branch.rootHandle, nullptr);
    bool allOff = true;
    for (uint32_t i = 0; i < branch.offCount; ++i) {
        AcpiStatus status = acpi.evaluateObject(branch.offResources[i], "_OFF", nullptr, nullptr);
        int32_t state = readResourceState(branch.offResources[i]);
        allOff &= state == 0;
        KernelLog::logInfo(KernelLog::Category::Hardware, "dGPU", "power off", "%s._OFF status=0x%x state=%d",
                           describeHandle(branch.offResources[i], name, sizeof(name)), status, state);
    }
    return allOff;
}

bool powerOff() {
    if (!discoverBranch()) return false;
    if (countActiveBranchServices() && !detachBranch()) return false;
    bool off = switchResourcesOff();
    if (off) KernelLog::logInfo(KernelLog::Category::Hardware, "dGPU", "power off", "dGPU branch powered off");
    else KernelLog::logWarning(KernelLog::Category::Hardware, "dGPU", "power off", "Firmware left some power resources on");
    return off;
}

bool powerOn() {
    if (!discoverBranch()) return false;
    char name[128];
    for (uint32_t i = 0; i < branch.onCount; ++i) {
        if (readResourceState(branch.onResources[i]) == 1) continue;
        AcpiStatus status = acpi.evaluateObject(branch.onResources[i], "_ON", nullptr, nullptr);
        KernelLog::logInfo(KernelLog::Category::Hardware, "dGPU", "power on", "%s._ON status=0x%x state=%d",
                           describeHandle(branch.onResources[i], name, sizeof(name)), status, readResourceState(branch.onResources[i]));
    }
    for (uint32_t i = 0; i < branch.offCount; ++i) {
        if (readResourceState(branch.offResources[i]) != 1) {
            KernelLog::logError(KernelLog::Category::Hardware, "dGPU", "power on", "%s stayed off; firmware policy (e.g. a vendor dGPU-disable mode) may be active",
                                describeHandle(branch.offResources[i], name, sizeof(name)));
            return false;
        }
    }
    uint32_t first = branch.functionCount ? branch.functions[0] : 0;
    uint32_t waited = 0;
    while (first && read16(branch.rootPort, first, kIOPCIConfigVendorID) == 0xffff && waited < 2000) {
        IOSleep(10);
        waited += 10;
    }
    IOReturn result = branch.rootPort->kernelRequestProbe(kIOPCIProbeOptionNeedsScan | kIOPCIProbeOptionDone);
    IOSleep(500);
    KernelLog::logInfo(KernelLog::Category::Hardware, "dGPU", "power on", "Link wait=%u ms rescan=0x%x devices now=%u",
                       waited, result, countActiveBranchServices());
    return true;
}

int32_t queryPowerState() {
    IOLockLock(stateLock);
    bool transitioning = busy;
    bool found = branchFound;
    IOLockUnlock(stateLock);
    if (transitioning) return 2;
    if (!found || !branch.offCount) return -1;
    uint32_t on = 0, off = 0;
    for (uint32_t i = 0; i < branch.offCount; ++i) {
        int32_t state = readResourceState(branch.offResources[i]);
        if (state == 1) ++on;
        else if (state == 0) ++off;
    }
    return on == branch.offCount ? 1 : off == branch.offCount ? 0 : 2;
}

enum class Request : uintptr_t { Discover, Off, On, Reassert };

void runRequest(void *argument, wait_result_t) {
    auto request = static_cast<Request>(reinterpret_cast<uintptr_t>(argument));
    if (request == Request::Discover) {
        IOSleep(15000);
        discoverBranch();
        if (branchFound && checkKernelArgument("-rmbdgpuoff")) {
            desiredPower = 0;
            powerOff();
        }
    } else if (request == Request::Off) {
        powerOff();
    } else if (request == Request::On) {
        powerOn();
    } else if (branchFound && !countActiveBranchServices()) {
        for (uint32_t i = 0; i < branch.offCount; ++i) {
            if (readResourceState(branch.offResources[i]) == 1) {
                KernelLog::logInfo(KernelLog::Category::Hardware, "dGPU", "wake", "Power resources came back on after wake; switching off again");
                switchResourcesOff();
                break;
            }
        }
    }
    IOLockLock(stateLock);
    busy = false;
    IOLockUnlock(stateLock);
    thread_terminate(current_thread());
}

bool startRequest(Request request) {
    IOLockLock(stateLock);
    if (busy) {
        IOLockUnlock(stateLock);
        return false;
    }
    busy = true;
    if (request == Request::Off) desiredPower = 0;
    else if (request == Request::On) desiredPower = 1;
    IOLockUnlock(stateLock);
    thread_t thread;
    if (kernel_thread_start(runRequest, reinterpret_cast<void *>(static_cast<uintptr_t>(request)), &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
        return true;
    }
    IOLockLock(stateLock);
    busy = false;
    IOLockUnlock(stateLock);
    KernelLog::logError(KernelLog::Category::Hardware, "dGPU", "request", "Unable to start worker");
    return false;
}

IOReturn handlePowerEvent(void *, void *, UInt32 type, IOService *, void *, vm_size_t) {
    if (type == kIOMessageSystemHasPoweredOn && desiredPower == 0 && branchFound) startRequest(Request::Reassert);
    return kIOReturnSuccess;
}

int handleSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    int value = queryPowerState();
    int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr) return error;
    if (value != 0 && value != 1) return EINVAL;
    return startRequest(value ? Request::On : Request::Off) ? 0 : EBUSY;
}

SYSCTL_PROC(_debug, OID_AUTO, dgpu_power, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, handleSysctl, "I",
            "Discrete GPU power through ACPI _PR3: -1 unavailable, 0 off, 1 on, 2 busy or mixed");

template <typename T>
bool solve(KernelPatcher &patcher, size_t index, const char *symbol, T &function) {
    function = reinterpret_cast<T>(patcher.solveSymbol(index, symbol));
    if (!function) KernelLog::logError(KernelLog::Category::Hook, "dGPU", "resolve", "%s unavailable: error=%d", symbol, static_cast<int>(patcher.getError()));
    patcher.clearError();
    return function != nullptr;
}

}

bool resolveDiscreteGpuAcpi(KernelPatcher &patcher, size_t index) {
    AcpiFunctions functions {};
    bool resolved = solve(patcher, index, "_AcpiGetHandle", functions.getHandle) &
        solve(patcher, index, "_AcpiEvaluateObject", functions.evaluateObject) &
        solve(patcher, index, "_AcpiGetName", functions.getName) &
        solve(patcher, index, "_AcpiGetType", functions.getType) &
        solve(patcher, index, "_AcpiGetParent", functions.getParent) &
        solve(patcher, index, "_AcpiWalkNamespace", functions.walkNamespace);
    if (!resolved) return false;
    acpi = functions;
    __atomic_store_n(&acpiReady, true, __ATOMIC_RELEASE);
    KernelLog::logInfo(KernelLog::Category::Hook, "dGPU", "resolve", "ACPICA entry points resolved");
    return true;
}

bool startDiscreteGpuPower() {
    if (stateLock) return true;
    stateLock = IOLockAlloc();
    if (!stateLock) return false;
    sysctl_register_oid(&sysctl__debug_dgpu_power);
    powerNotifier = registerPrioritySleepWakeInterest(handlePowerEvent, nullptr, nullptr);
    if (!powerNotifier) KernelLog::logWarning(KernelLog::Category::Hardware, "dGPU", "start", "Wake notification unavailable");
    KernelLog::logInfo(KernelLog::Category::Hardware, "dGPU", "start", "debug.dgpu_power registered");
    return startRequest(Request::Discover);
}
