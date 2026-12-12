// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-FileCopyrightText: 2026 macOS-DroidVM contributors
// SPDX-License-Identifier: BSD-2-Clause-Patent
// AVFAccelerator: a GPU-less IOAccelerator, so that macOS's Metal finds a device and WindowServer composites in software.
//
// The tablet's VM has no GPU. Without a Metal device, SkyLight gives up after 30 seconds ("No suitable Metal devices present";
// macOS-DroidVM docs/TODO-gpu.md, run 18). Metal.framework watches IOServiceMatching("IOAccelerator"); for each accelerator, IOGPU's
// +[IOGPUMetalDevice registerAcceleratorService:] reads MetalPluginName and MetalPluginClassName, loads /Library/GPUBundles/<name>.bundle
// and registers what -[<class> initWithAcceleratorPort:] returns (macOS-DroidVM docs/TODO-gpu.md:128). Our plugin
// (avf/metal/AVFSoftMetal.mm) is a device without a GPU behind it: its acceleratorPort stays 0, the value SkyLight takes to mean
// "composite on the CPU" (CompositorSW; macOS-DroidVM overlay/metal/NativeAdrenoMetalPlugin.mm, and macos-pixel8a's notes).
//
// This service carries those two properties and nothing else. It matches IOResources (no device), is named after Apple's accelerator
// class as macOS-DroidVM's DroidVMGpuKext.cpp is (sandbox profiles name AGXAccelerator), and logs who opens it or reads the plugin
// name, so a boot log shows how far discovery got. Opens are refused: the plugin has no use for a connection.
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/graphics/IOAccelerator.h>
#include <pexpert/pexpert.h>

extern "C" void proc_selfname(char *, int);

class AGXAccelerator : public IOAccelerator {
  OSDeclareDefaultStructors(AGXAccelerator)
public:
  bool start(IOService *provider) override;
  IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties, IOUserClient **handler) override;
  OSObject *copyProperty(const OSSymbol *key) const override;
  OSObject *copyProperty(const OSString *key) const override;
  OSObject *copyProperty(const char *key) const override;
};

OSDefineMetaClassAndStructors(AGXAccelerator, IOAccelerator)

bool AGXAccelerator::start(IOService *provider)
{
  unsigned enabled = 1;
  PE_parse_boot_argn("avf-accelerator", &enabled, sizeof(enabled));
  if (!enabled || !IOAccelerator::start(provider))
    return false;
  registerService();
  OSObject *name = getProperty("MetalPluginName");
  OSString *string = OSDynamicCast(OSString, name);
  IOLog("AVFAccelerator: Metal plugin %s, no GPU (software compositing)\n", string ? string->getCStringNoCopy() : "(none)");
  return true;
}

IOReturn AGXAccelerator::newUserClient(task_t, void *, UInt32 type, OSDictionary *, IOUserClient **handler)
{
  static unsigned logged;
  if (logged < 32) {
    logged++;
    char name[20] = {};
    proc_selfname(name, sizeof(name));
    IOLog("AVFAccelerator: %s opens the accelerator, type %#x: refused\n", name, unsigned(type));
  }
  if (handler)
    *handler = nullptr;
  return kIOReturnUnsupported;
}

static void notePropertyRead(const char *key)
{
  static unsigned logged;
  if (key && !strcmp(key, "MetalPluginName") && logged < 16) {
    logged++;
    char name[20] = {};
    proc_selfname(name, sizeof(name));
    IOLog("AVFAccelerator: %s reads MetalPluginName\n", name);
  }
}

OSObject *AGXAccelerator::copyProperty(const OSSymbol *key) const
{
  notePropertyRead(key ? key->getCStringNoCopy() : nullptr);
  return IORegistryEntry::copyProperty(key);
}

OSObject *AGXAccelerator::copyProperty(const OSString *key) const
{
  notePropertyRead(key ? key->getCStringNoCopy() : nullptr);
  return IORegistryEntry::copyProperty(key);
}

OSObject *AGXAccelerator::copyProperty(const char *key) const
{
  notePropertyRead(key);
  return IORegistryEntry::copyProperty(key);
}
