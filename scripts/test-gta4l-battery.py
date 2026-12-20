#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Static and host tests for the gta4l read-only battery service.

The reader samples PMI632 QGauge/SMB5 through the SPMI observer and only
writes the observer command word. The pure-C model is compiled on the host
with real raw conversions, the OCV table, coulomb counting, charger stages,
the full latch and unplug behavior. No kernel, image or device is touched.
"""
import argparse
import re
import shutil
import subprocess
import tempfile
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BOARD = ROOT / 'board.toml'
DEFAULTS = ROOT / 'configs' / 'gta4l_18_bootargs'
DEFCONFIG = ROOT / 'configs' / 'gta4l_18_defconfig'
DEFCONFIG17 = ROOT / 'configs' / 'gta4l_defconfig'
HEADER = ROOT / 'package' / 'Gta4lBattery.h'
CORE = ROOT / 'package' / 'Gta4lBatteryCore.c'
MAIN = ROOT / 'package' / 'Gta4lBattery.c'
SERVICE = ROOT / 'package' / 'Gta4lBatteryService.cpp'
BUILD = ROOT / 'scripts' / 'build-gta4l-battery.py'
TEST_C = ROOT / 'scripts' / 'test-gta4l-battery-core.c'
TEST_SERVICE = ROOT / 'scripts' / 'test-gta4l-battery-service.cpp'
PATCH = ROOT / 'patches' / 'xnu' / 'gta4l-battery.patch'
PATCH17 = ROOT / 'patches' / 'xnu-10063' / 'gta4l-battery.patch'
SERIES = [ROOT / 'patches' / 'xnu' / 'series-18',
          ROOT / 'patches' / 'xnu' / 'series-18-core']
SERIES17 = [ROOT / 'patches' / 'xnu' / 'series']


SERVICE_STUB = r"""
#pragma once
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

namespace stub {
enum class Kind { Boolean, Number, Symbol, Dictionary };
struct Prop {
	Kind kind = Kind::Symbol;
	bool boolean = false;
	uint64_t number = 0;
	std::string symbol;
	std::map<std::string, uint64_t> dictionary;
};
inline std::vector<std::string> &logs(void)
{
	static std::vector<std::string> v;
	return v;
}
}

inline std::vector<std::string> &stubLogs(void) { return stub::logs(); }

inline void IOLog(const char *fmt, ...)
{
	char buf[256];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	stubLogs().push_back(std::string(buf));
}

class OSObject {
public:
	virtual ~OSObject() = default;
	void retain() const {}
	void release() const {}
};

class OSBoolean : public OSObject {
public:
	explicit OSBoolean(bool value) : value_(value) {}
	bool value() const { return value_; }
private:
	bool value_;
};
inline OSBoolean gOSBooleanTrue(true);
inline OSBoolean gOSBooleanFalse(false);
#define kOSBooleanTrue (&gOSBooleanTrue)
#define kOSBooleanFalse (&gOSBooleanFalse)

class OSNumber : public OSObject {
public:
	uint64_t value = 0;
	unsigned int bits = 0;
	OSNumber(uint64_t v, unsigned int b) : value(v), bits(b) {}
	static OSNumber *withNumber(unsigned long long v, unsigned int b)
	{
		return new OSNumber((uint64_t)v, b);
	}
};

class OSSymbol : public OSObject {
public:
	std::string text;
	explicit OSSymbol(const char *s) : text(s ? s : "") {}
	static OSSymbol *withCString(const char *s) { return new OSSymbol(s); }
};

class OSDictionary : public OSObject {
public:
	std::map<std::string, OSObject *> entries;
	static OSDictionary *withCapacity(unsigned int) { return new OSDictionary(); }
	void setObject(const char *key, OSObject *obj)
	{
		entries[std::string(key)] = obj;
	}
	void setObject(const OSSymbol *key, OSObject *obj)
	{
		if (key) entries[key->text] = obj;
	}
};

#define kIOPMPSAdapterDetailsKey "AdapterDetails"
#define kIOPMPSAdapterDetailsFamilyKey "FamilyCode"
#define kIOPMPSAdapterDetailsWattsKey "Watts"
#define kIOPMPSAdapterDetailsVoltage "Voltage"
#define kIOPMPSAdapterDetailsAmperageKey "Amperage"
enum {
	kIOPSFamilyCodeUSBUnknown = 0,
	kIOPSFamilyCodeUSBAdapter = 1,
	kIOPSFamilyCodeUSBCTypeC = 2
};
enum {
	kIOPMSetACAdaptorConnected = 1 << 0,
	kIOPMSetValue = 1 << 1
};
enum { kIOServiceSynchronous = 1 };

class IOPMrootDomain;
class IOService : public OSObject {
public:
	inline static IOPMrootDomain *sDomain = nullptr;
	bool registered = false;
	IOService *attached_to = nullptr;
	std::string serviceName;
	static IOPMrootDomain *getPMRootDomain(void);
	virtual bool init(void) { return true; }
	virtual bool start(IOService *) { return true; }
	virtual void stop(IOService *) {}
	bool attach(IOService *parent) { attached_to = parent; return true; }
	void setName(const char *name) { serviceName = name ? name : ""; }
	bool registerService(int = 0) { registered = true; return true; }
};

class IOPMrootDomain : public IOService {
public:
	int notificationCount = 0;
	int lastNotification = 0;
	void receivePowerNotification(int mask)
	{
		notificationCount++;
		lastNotification = mask;
	}
};
inline IOPMrootDomain *IOService::getPMRootDomain(void) { return sDomain; }

class IOPMPowerSource : public IOService {
public:
	inline static IOPMPowerSource *sLast = nullptr;
	std::map<std::string, stub::Prop> props;
	bool installed = false;
	bool external = false;
	bool externalCapable = false;
	bool charging = false;
	unsigned int currentCapacity = 0;
	unsigned int maxCapacity = 0;
	unsigned int voltage = 0;
	int amperage = 0;
	int timeRemaining = 0;
	bool atWarn = false;
	bool atCritical = false;
	unsigned int updateStatusCount = 0;
	IOPMPowerSource() { sLast = this; }
	virtual ~IOPMPowerSource() = default;
	void setPSProperty(const OSSymbol *key, OSObject *obj)
	{
		if (!key) return;
		stub::Prop p;
		if (auto *n = dynamic_cast<OSNumber *>(obj)) {
			p.kind = stub::Kind::Number;
			p.number = n->value;
		} else if (auto *b = dynamic_cast<OSBoolean *>(obj)) {
			p.kind = stub::Kind::Boolean;
			p.boolean = b->value();
		} else if (auto *sym = dynamic_cast<OSSymbol *>(obj)) {
			p.kind = stub::Kind::Symbol;
			p.symbol = sym->text;
		} else if (auto *d = dynamic_cast<OSDictionary *>(obj)) {
			p.kind = stub::Kind::Dictionary;
			for (auto &e : d->entries) {
				if (auto *num = dynamic_cast<OSNumber *>(e.second)) {
					p.dictionary[e.first] = num->value;
				}
			}
		}
		props[key->text] = p;
	}
	void setBatteryInstalled(bool v) { installed = v; }
	void setExternalConnected(bool v) { external = v; }
	void setExternalChargeCapable(bool v) { externalCapable = v; }
	void setIsCharging(bool v) { charging = v; }
	void setCurrentCapacity(unsigned int v) { currentCapacity = v; }
	void setMaxCapacity(int v) { maxCapacity = (unsigned int)v; }
	void setVoltage(unsigned int v) { voltage = v; }
	void setAmperage(int v) { amperage = v; }
	void setAtWarnLevel(bool v) { atWarn = v; }
	void setAtCriticalLevel(bool v) { atCritical = v; }
	void setTimeRemaining(int v) { timeRemaining = v; }
	void updateStatus(void) { updateStatusCount++; }
};

#define OSDeclareDefaultStructors(cls) public: cls(); virtual ~cls(); private:
#define OSDefineMetaClassAndStructors(cls, super) cls::cls() : super() {} cls::~cls() {}
#define OSSafeReleaseNULL(ptr) do { \
	if ((ptr) != nullptr) { \
		(ptr)->release(); \
		(ptr) = nullptr; \
	} \
} while (0)
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--require', action='store_true')
    args = parser.parse_args()
    paths = [BOARD, DEFAULTS, DEFCONFIG, DEFCONFIG17, HEADER, CORE, MAIN,
             SERVICE, BUILD, TEST_C, TEST_SERVICE, PATCH, PATCH17, *SERIES,
             *SERIES17]
    for path in paths:
        if not path.is_file():
            if args.require:
                raise SystemExit(f'missing input: {path}')
            print('SKIP: missing input ' + str(path))
            return
    header = HEADER.read_text()
    core = CORE.read_text()
    main_c = MAIN.read_text()
    service = SERVICE.read_text()
    assert '#define GTA4L_BATTERY_ARG "gta4l-battery"' in header
    assert 'struct gta4l_battery_sample' in header
    assert 'void gta4l_battery_report(' in header

    for needle in ('194637', '152588', '305176', '7040', '4377700',
                   '3866700', '3000000', '0x8000'):
        assert needle in core, needle
    assert 'Gta4lBattery.h' in core and 'IOKit' not in core
    assert 'panic(' not in core
    assert '#include <sys/types.h>' in main_c
    assert 'clock_get_uptime' in main_c
    stores = re.findall(r'batt_write32\s*\(([^;]+)\)\s*;', main_c)
    assert len(stores) == 3, f'expected observer + B3a write stores, found {len(stores)}'
    assert 'BATT_SPMI_OBS_CMD' in stores[0] and 'channel' in stores[0]
    assert 'BATT_SPMI_WDATA0' in stores[1]
    assert 'BATT_SPMI_OBS_CMD' in stores[2]
    assert not re.search(r'\*\(volatile[^)]*\)\s*=', main_c), 'raw MMIO store'
    assert not re.search(r'batt_write[lq]\s*\(', main_c), 'arbitrary write'
    for needle in ('BATT_SPMI_CHNLS_BASE 0x01e00000u',
                   'BATT_SPMI_CHNLS_SIZE 0x1000u',
                   'BATT_SPMI_CHNLS_STRIDE 0x10000u',
                   'BATT_MISC_WDOG_PET 0x43u',
                   'BATT_SMB5_CHG_ENABLE_CMD 0x42u',
                   'batt_ee0_apid(0x210u)', 'batt_ee0_apid(0x216u)',
                   'owner == 0u', 'BATT_SPMI_STATUS_ERRORS',
                   'persist != 0 && persist != 1',
                   'GTA4L_BATTERY_PERSIST_ARG', 'batt_persist_disabled'):
        assert needle in main_c, needle
    assert 'channel == batt_spmi_ctx.ch216 && offset == BATT_MISC_WDOG_PET' in main_c
    assert 'channel == batt_spmi_ctx.ch210 &&' in main_c
    assert 'batt_spmi_write8(batt_spmi_ctx.ch216,\n\t\t    BATT_MISC_WDOG_PET, 1u)' in main_c
    assert 'batt_spmi_write8(batt_spmi_ctx.ch210,\n\t\t    BATT_SMB5_CHG_ENABLE_CMD, 0u)' in main_c
    assert 'batt_spmi_write8(batt_spmi_ctx.ch210,\n\t\t\t    BATT_SMB5_CHG_ENABLE_CMD, 1u)' in main_c
    assert 'panic(' not in main_c
    assert 'setNumber(fFullyCharged' not in service, 'FullyCharged must be a boolean'
    assert 'setFlag(fFullyCharged' in service
    assert 'BATT_RESISTANCE_UOHM 350000' in core and 'GTA4L_BATTERY_POLL_MS 3000u' in header
    assert 'gta4l_battery_persist_step' in core and 'GTA4L_BATTERY_PERSIST_MAX 1' in header
    for needle in ('BATT_SPMI_CNFG_BASE 0x01c0a000u',
                   'BATT_SPMI_CNFG_SIZE 0x1000u', 'BATT_SPMI_OWNERSHIP 0x0700u',
                   'batt_log_ownership(0x210u)', 'batt_log_ownership(0x213u)',
                   'batt_log_ownership(0x216u)', 'batt_log_u8()'):
        assert needle in main_c, needle
    assert 'batt_write32(batt_spmi_ctx.cnfg' not in main_c
    for needle in ('kprintf("GTA4L-BATT u8 wd=%02x/%02x',
                   'batt_spmi_read8(0x15u, 0x44u)',
                   'batt_spmi_read8(0x15u, 0x0bu)',
                   'IOSleep(100);', 'batt_pet_logged'):
        assert needle in main_c, needle
    assert 'IODelay(100000)' not in main_c
    assert 'gta4l_battery_persist_step' in main_c and 'batt_persist_apply' in main_c
    assert 'GTA4L_BATTERY_PERSIST_ARG' in header
    assert 'gta4l_battery_start' in main_c and 'gta4l_battery_report' in main_c
    assert 'gta4l_battery_step' in main_c
    assert 'CW2017' not in core + main_c + service
    assert 'BATT_SE2' not in core + main_c + service
    assert 'class Gta4lBattery : public IOPMPowerSource' in service
    assert 'OSDefineMetaClassAndStructors(Gta4lBattery, IOPMPowerSource)' in service
    for needle in ('setExternalConnected', 'setExternalChargeCapable',
                   'setBatteryInstalled', 'setIsCharging',
                   'setCurrentCapacity', 'setMaxCapacity', 'setVoltage',
                   'setAmperage', 'setTimeRemaining', 'DesignCapacity',
                   'FullyCharged', 'registerService', 'updateStatus',
                   'gta4l_battery_report', 'AppleRawExternalConnected',
                   'AppleRawCurrentCapacity', 'AppleRawMaxCapacity',
                   'NominalChargeCapacity', 'setFlag(fRawExternal'):
        assert needle in service, needle
    assert not re.search(r'\*\(volatile|ml_io_map|SPMI', service)

    board = tomllib.loads(BOARD.read_text())
    archives18 = board['os_overrides']['ipados-18.7.12-22H390']['kernel']['archives']
    assert 'build-gta4l-battery.py' in archives18
    assert 'build-gta4l-battery.py' in board['kernel']['archives']
    defconfig = DEFCONFIG.read_text()
    assert 'build/gta4l-battery/libGta4lBattery.a' in defconfig
    assert 'build/gta4l-battery/libGta4lBattery.a' in DEFCONFIG17.read_text()
    defaults = [line.split('#', 1)[0].strip()
                for line in DEFAULTS.read_text().splitlines()]
    assert not any(x.startswith('gta4l-chg-persist') for x in defaults)
    assert 'gta4l-battery=0' not in defaults
    # Persistence defaults on in code; 17 keeps its explicit 972-byte line.
    assert 'int persist = 1;' in main_c and 'persist = 1;' in main_c
    assert 'int persist = 0;' not in main_c
    cmd17 = board['payload']['kernel_args']
    assert 'gta4l-chg-persist=1' in cmd17
    assert 'gta4l-battery=0' not in cmd17
    line17 = ' '.join(cmd17)
    assert len(line17) <= 1000, f'17 command line {len(line17)} B exceeds 1000'
    diagnostic17 = ' '.join(cmd17 + ['gta4l-log=1'])
    assert len(diagnostic17) < 1024, f'17 diagnostic line {len(diagnostic17)} B exceeds 1024'
    for series in SERIES:
        assert 'gta4l-battery.patch' in series.read_text(), series.name
    for series in SERIES17:
        lines = [line for line in series.read_text().splitlines()
                 if line.strip() and not line.startswith('#')]
        assert 'device:patches/xnu-10063/gta4l-battery.patch' in lines, series.name
        assert 'device:patches/xnu-10063/gta4l-reset.patch' in lines, series.name
        assert 'device:patches/xnu-10063/gta4l-usb.patch' in lines, series.name
        assert (lines.index('device:patches/xnu-10063/gta4l-battery.patch') <
                lines.index('device:patches/xnu-10063/gta4l-reset.patch') <
                lines.index('device:patches/xnu-10063/gta4l-usb.patch')), series.name
    patch = PATCH.read_text()
    assert 'gta4l_battery_start();' in patch
    assert 'gta4l_boot_args_log();' in patch
    patch17 = PATCH17.read_text()
    for needle in ('--- a/bsd/kern/bsd_init.c', '+++ b/bsd/kern/bsd_init.c',
                   '@@ -815,6 +815,10 @@',
                   'extern void gta4l_handoff_audit_run(void);',
                   'gta4l_handoff_audit_run();',
                   'extern void gta4l_battery_start(void);',
                   'gta4l_battery_start();'):
        assert needle in patch17, needle
    assert 'gta4l_boot_args_log();' not in patch17
    reset17 = (ROOT / 'patches' / 'xnu-10063' / 'gta4l-reset.patch').read_text()
    usb17 = (ROOT / 'patches' / 'xnu-10063' / 'gta4l-usb.patch').read_text()
    assert '@@ -819,6 +819,10 @@' in reset17 and 'gta4l_battery_start();' in reset17
    assert '@@ -823,6 +823,10 @@' in usb17 and 'gta4l_reset_start();' in usb17
    assert not (ROOT / 'package' / 'Gta4lBatteryProbe.c').exists()

    compiler = shutil.which('cc') or shutil.which('gcc') or shutil.which('clang')
    assert compiler, 'host C compiler required for the battery core test'
    with tempfile.TemporaryDirectory(prefix='gta4l-battery-') as tmp:
        exe = Path(tmp) / 'test-gta4l-battery-core'
        subprocess.run([compiler, '-std=c11', '-Wall', '-Wextra', '-Werror',
                        '-I', str(ROOT / 'package'), str(TEST_C), str(CORE),
                        '-o', str(exe)], check=True)
        result = subprocess.run([str(exe)], check=True, text=True,
                                stdout=subprocess.PIPE)
        assert result.stdout.startswith('PASS gta4l battery core')

        # Host-run the IOPMPowerSource service against minimal IOKit stubs.
        stubs = Path(tmp) / 'stubs'
        stub_hpp = stubs / 'stub.hpp'
        stub_hpp.parent.mkdir(parents=True, exist_ok=True)
        stub_hpp.write_text(SERVICE_STUB)
        for header in ('IOKit/IOService.h', 'IOKit/IOLib.h',
                       'IOKit/pwr_mgt/IOPMPowerSource.h',
                       'IOKit/pwr_mgt/IOPM.h', 'IOKit/pwr_mgt/IOPMPrivate.h',
                       'IOKit/pwr_mgt/RootDomain.h',
                       'libkern/c++/OSBoolean.h',
                       'libkern/c++/OSDictionary.h',
                       'libkern/c++/OSNumber.h',
                       'libkern/c++/OSSymbol.h'):
            path = stubs / header
            path.parent.mkdir(parents=True, exist_ok=True)
            rel = Path(*(['..'] * (len(Path(header).parts) - 1)), 'stub.hpp')
            path.write_text(f'#include "{rel}"\n')
        cxx = shutil.which('c++') or shutil.which('g++') or shutil.which('clang++')
        assert cxx, 'host C++ compiler required for the battery service test'
        sexe = Path(tmp) / 'test-gta4l-battery-service'
        subprocess.run([cxx, '-std=c++17', '-Wall', '-Wextra', '-Werror',
                        '-I', str(stubs), '-I', str(ROOT / 'package'),
                        str(TEST_SERVICE), str(SERVICE), '-o', str(sexe)],
                       check=True)
        sresult = subprocess.run([str(sexe)], check=True, text=True,
                                 stdout=subprocess.PIPE)
        assert sresult.stdout.startswith('PASS gta4l battery service host')
    print('PASS gta4l battery service: read-only SPMI, QGauge model, '
          'IOPMPowerSource publication, defaults and 17/18 wiring')


if __name__ == '__main__':
    main()
