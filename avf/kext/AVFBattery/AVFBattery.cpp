// SPDX-FileCopyrightText: 2026 DarwinDroid contributors
// SPDX-License-Identifier: BSD-2-Clause-Patent
// AVFBattery: the tablet's battery as the Mac's own, a kernel power source (IOPMPowerSource) that ddpowerd fills in.
//
// ddpowerd (avf/power) gets the tablet's battery from the DarwinDroid app over vsock. It first published it from user space
// (IOPSCreatePowerSource), the way UPS daemons add theirs. powerd lists such a battery, but only a kernel power source decides
// what the Mac runs on: unplugged, pmset said "Now drawing from 'AC Power'" over a discharging InternalBattery-0, and Control Center
// dropped its battery icon until it was restarted, which then showed a plug (2026-12-10, gp61). A Mac's own battery is a kernel
// IOPMPowerSource (AppleSmartBattery) that powerd finds by its class; this driver is one, with no hardware behind it.
//
// AVFBattery matches IOResources and adds one AVFBatterySource (an IOPMPowerSource) below itself. The source starts with
// BatteryInstalled false, so a VM without the app (or with an older ddpowerd) shows no battery. ddpowerd, as root, writes the
// battery with IORegistryEntrySetCFProperties: a dictionary of IOPM power-source keys (IOKit/pwr_mgt/IOPM.h), of which the source
// takes the ones listed in kKeys with the type given there (all or none) and then calls updateStatus(), which copies them into the registry and
// tells powerd (kIOPMMessageBatteryStatusHasChanged). Other keys and callers that are not root are refused.
//
// avf-battery=0 leaves the driver out.
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>

extern "C" task_t current_task(void);

namespace {
enum class Kind { flag, number };
struct Key { const char *name; Kind kind; };
// What powerd and System Settings read from a Mac's battery. Capacities are percent (MaxCapacity 100, as on Apple silicon Macs);
// times are minutes, Amperage mA (negative while discharging), Voltage mV, Temperature hundredths of a degree Celsius.
constexpr Key kKeys[] = {
  {kIOPMPSBatteryInstalledKey, Kind::flag},     {kIOPMPSExternalConnectedKey, Kind::flag},
  {kIOPMPSExternalChargeCapableKey, Kind::flag}, {kIOPMPSIsChargingKey, Kind::flag},
  {kIOPMFullyChargedKey, Kind::flag},            {kIOPMPSAtWarnLevelKey, Kind::flag},
  {kIOPMPSAtCriticalLevelKey, Kind::flag},       {kIOPMPSCurrentCapacityKey, Kind::number},
  {kIOPMPSMaxCapacityKey, Kind::number},         {kIOPMPSDesignCapacityKey, Kind::number},
  {kIOPMPSTimeRemainingKey, Kind::number},       {kIOPMPSAmperageKey, Kind::number},
  {"InstantAmperage", Kind::number},             {kIOPMPSVoltageKey, Kind::number},
  {kIOPMPSCycleCountKey, Kind::number},          {kIOPMPSLocationKey, Kind::number},
  {"AvgTimeToEmpty", Kind::number},              {"AvgTimeToFull", Kind::number},
  {"InstantTimeToEmpty", Kind::number},          {kIOPMPSBatteryTemperatureKey, Kind::number},
};

bool fits(const Key &k, OSObject *value)
{
  return k.kind == Kind::flag ? OSDynamicCast(OSBoolean, value) != nullptr : OSDynamicCast(OSNumber, value) != nullptr;
}
}

class AVFBatterySource : public IOPMPowerSource {
  OSDeclareDefaultStructors(AVFBatterySource)
public:
  bool setUp();
  IOReturn setProperties(OSObject *properties) override;
};

OSDefineMetaClassAndStructors(AVFBatterySource, IOPMPowerSource)

// No battery until ddpowerd says otherwise; full and on external power meanwhile, as a desktop Mac would be.
bool AVFBatterySource::setUp()
{
  setBatteryInstalled(false);
  setExternalConnected(true);
  setExternalChargeCapable(true);
  setIsCharging(false);
  setMaxCapacity(100);
  setCurrentCapacity(100);
  setLocation(0);
  if (OSString *name = OSString::withCString("Tablet Battery")) {
    setProperty(kIOPMDeviceNameKey, name);
    name->release();
  }
  updateStatus();
  return true;
}

IOReturn AVFBatterySource::setProperties(OSObject *properties)
{
  if (IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
    return kIOReturnNotPrivileged;
  OSDictionary *d = OSDynamicCast(OSDictionary, properties);
  if (!d)
    return kIOReturnBadArgument;
  // All or nothing: every key must be one of kKeys with its type before any is taken.
  unsigned known = 0;
  for (const Key &k : kKeys) {
    OSObject *value = d->getObject(k.name);
    if (!value)
      continue;
    if (!fits(k, value))
      return kIOReturnBadArgument;
    known++;
  }
  if (known != d->getCount())
    return kIOReturnUnsupported;
  for (const Key &k : kKeys) {
    OSObject *value = d->getObject(k.name);
    if (!value)
      continue;
    const OSSymbol *key = OSSymbol::withCString(k.name);
    if (!key)
      return kIOReturnNoMemory;
    setPSProperty(key, value);
    key->release();
  }
  updateStatus();
  return kIOReturnSuccess;
}

class AVFBattery : public IOService {
  OSDeclareDefaultStructors(AVFBattery)
public:
  bool start(IOService *provider) override;
};

OSDefineMetaClassAndStructors(AVFBattery, IOService)

bool AVFBattery::start(IOService *provider)
{
  unsigned enabled = 1;
  PE_parse_boot_argn("avf-battery", &enabled, sizeof(enabled));
  if (!enabled || !IOService::start(provider))
    return false;
  AVFBatterySource *source = OSTypeAlloc(AVFBatterySource);
  if (!source || !source->init() || !source->setUp() || !source->attach(this)) {
    if (source)
      source->release();
    IOLog("AVFBattery: cannot create the power source\n");
    return false;
  }
  source->registerService();
  source->release();   // the registry holds it now
  registerService();
  IOLog("AVFBattery: power source ready (no battery until ddpowerd reports one)\n");
  return true;
}
