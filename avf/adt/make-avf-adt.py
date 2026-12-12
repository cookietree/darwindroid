#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Apple device tree (ADT) of the Android AVF VM (crosvm on MediaTek GenieZone) for the macOS-DroidVM k27 kernel.

It runs macOS-DroidVM's own make_adt (scripts/run-macos-vm.py: the pinned Droid-VM make-droidvm-adt.py with
macOS-DroidVM's patches for the macOS 27 kernel) and changes only what differs on AVF:

  - Serial: AVF's crosvm has the four 16550 COM ports and no SBSA UART. They become /arm-io/com1..com4 ("ns16550a",
    AAPL,phandle), and /defaults droidvm,serial-device names the one /chosen stdout-path points at. The kernel's NS16550_UART
    driver (Droid-VM's droidvm-serial-uarts.patch) reads them. The ports lie below the arm-io
    base, so their reg offset wraps; the kernel adds it to the base.
  - Timebase: GenieZone on MT6991 runs the architected counter at 13 MHz, not Qualcomm's 19.2 MHz.
  - RAM: an AVF VM declares all of its RAM in the FDT /memory, so there is no --dram-base (DroidVM's boot shim window).
  - PCI: AVF's host is pci-host-cam-generic, with INTx only (no MSI frame). /arm-io/pcie carries its CAM window and the
    FDT's interrupt-map as gic-spi per slot, for a board virtio-pci driver.

    make-avf-adt.py --workspace /opt/darwindroid/macOS-DroidVM --fdt vm.dtb --output kernel.macho.adt
"""
import argparse
import importlib.util
import os
from pathlib import Path
import shlex
import subprocess
import sys
import types

TIMEBASE_HZ = 13_000_000

# Text patches applied to the tool make_adt writes (out/adt/make-droidvm-adt.py), after macOS-DroidVM's own.
# Each marker must appear exactly once, so a changed upstream tool fails loudly instead of building a wrong tree.
DESCRIBE_MARKER = "    vm = describe(fdt_nodes)\n"
DESCRIBE_ADDITION = """\
    # AVF: the 16550 COM ports in FDT order (crosvm's num), the console the stdout-path names, the PCI CAM host.
    avf_coms = [reg_pairs(props['reg'])[0] for props in fdt_nodes.values()
                if 'ns16550a' in strings_of(props.get('compatible', b''))][:4]
    avf_stdout = fdt_nodes.get('/chosen', {}).get('stdout-path', b'').rstrip(b'\\0').decode()
    avf_stdout_address = int(avf_stdout.split('@', 1)[1], 16) if '@' in avf_stdout else None
    avf_console = next((index for index, (address, _) in enumerate(avf_coms) if address == avf_stdout_address),
                       0 if avf_coms else None)
    avf_cam = [props for props in fdt_nodes.values() if 'pci-host-cam-generic' in strings_of(props.get('compatible', b''))]
"""
DEFAULTS_MARKER = "node('defaults', ["
DEFAULTS_ADDITION = ("node('defaults', [*([('droidvm,serial-device', struct.pack('<I', 0x44560001 + avf_console))]"
                     " if avf_console is not None else []), ")
ARMIO_MARKER = "              *[node('gpu', [('compatible', b'droidvm,gpu\\0'),"
ARMIO_ADDITION = """\
              *[node('com%d' % (index + 1), [('compatible', b'ns16550a\\0'),
                                              ('reg', struct.pack('<QQ', (address - ARMIO_BASE) % (1 << 64), size)),
                                              ('AAPL,phandle', struct.pack('<I', 0x44560001 + index))])
                for index, (address, size) in enumerate(avf_coms)],
              *[node('pcie', [('compatible', b'pci-host-cam-generic\\0'), ('device_type', b'pci\\0'),
                              ('reg', struct.pack('<QQ', address - ARMIO_BASE, size)),
                              # INTx per slot from the FDT's interrupt-map (slot in bits 15:11 of the child address,
                              # GIC SPI number), as GIC INTIDs: slot N's line is gic-spi[N] (0 for no line).
                              ('gic-spi', struct.pack('<32I', *[next((cells(props['interrupt-map'])[i + 8] + 32
                                                                      for i in range(0, len(cells(props['interrupt-map'])), 10)
                                                                      if cells(props['interrupt-map'])[i] >> 11 == slot), 0)
                                                                for slot in range(32)])),
                              ('dma-coherent', b'')])
                for props in avf_cam for address, size in [reg_pairs(props['reg'])[0]]],
"""


def patch_tool(path):
    text = path.read_text()
    for marker, replacement in ((DESCRIBE_MARKER, DESCRIBE_MARKER + DESCRIBE_ADDITION),
                                (DEFAULTS_MARKER, DEFAULTS_ADDITION),
                                (ARMIO_MARKER, ARMIO_ADDITION + ARMIO_MARKER)):
        if text.count(marker) != 1:
            raise SystemExit(f'{path}: expected one {marker.strip()!r}; the upstream ADT tool changed')
        text = text.replace(marker, replacement)
    path.write_text(text)


def load(workspace, root_uuid='00000000-0000-0000-0000-000000000000'):
    """macOS-DroidVM's scripts/run-macos-vm.py as a module, with the k27 product's switches and its ADT tool call adapted to AVF."""
    ws = Path(workspace).resolve()
    # make_adt applies macOS-DroidVM's macOS-kernel patches only with MACOS_KERNEL set; these match product-k27.json, minus
    # the devices AVF lacks (no MBI frame for MACOS_PCIE, no virtio-mmio data store: MACOS_DATA_PCI keeps its MMIO arguments out).
    env = {'MACOS_KERNEL': str(ws / 'out/k27/kc-k27.bin'), 'MACOS_ROOT_UUID': root_uuid, 'MACOS_LP_SIP0': '0x2',
           'MACOS_BOOT_MANIFEST_HASH': '1', 'MACOS_DATA_PCI': '1', 'MACOS_TAG': '27.2'}
    for name, value in env.items():
        os.environ.setdefault(name, value)
    for name in ('MACOS_PCIE', 'MACOS_DISPLAY', 'MACOS_IOFB'):
        os.environ.pop(name, None)

    sys.path.insert(0, str(ws / 'scripts'))
    spec = importlib.util.spec_from_file_location('run_macos_vm', ws / 'scripts/run-macos-vm.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)

    real_run = subprocess.run

    def run(command, *rest, **kwargs):
        if len(command) > 1 and str(command[1]).endswith('make-droidvm-adt.py'):
            tool = Path(command[1])
            patch_tool(tool)
            command = [sys.executable, str(tool), *command[2:]]
            if '--dram-base' in command:
                index = command.index('--dram-base')
                del command[index:index + 2]
            command += ['--timebase', str(TIMEBASE_HZ)]
            print('+', shlex.join(command), flush=True)
        return real_run(command, *rest, **kwargs)

    module.subprocess = types.SimpleNamespace(**{**vars(subprocess), 'run': run})
    return module


def default_cpu_types(count):
    """The cluster types of count started CPUs: the first half E, the rest P (MT6991 lists its four Cortex-A720 first, then the
    three X4 and the X925); one CPU: P, as before (untested as E: sched_amp places user threads on the P set), so a one-vCPU VM
    still runs no utility or background work.

    The kernel's scheduler is sched_amp, whose qos_max_parallelism gives utility, background and maintenance QoS the number of E
    cores. Without an E core the workqueue never starts a thread for constrained work at those QoS, so it never runs: an
    opendirectoryd lookup from a utility-QoS client (a root shell, launchd jobs) waited out its 60 s refresh timeout every time, while
    the same lookup from an Interactive job took 0.08 s."""
    return 'P' if count == 1 else 'E' * (count // 2) + 'P' * (count - count // 2)


def make(module, fdt, output, dram_size=None, unique_chip_id='47554e5941480001', cpu_regs='0', cpu_types=None):
    """The ADT for the VM whose FDT is fdt, by default with all of its RAM (the FDT /memory region, read with the tool's own
    parser; 2 MiB aligned, as the tool requires). cpu_types: each started CPU's cluster type, E or P, in order (default:
    default_cpu_types)."""
    tool_spec = importlib.util.spec_from_file_location('make_droidvm_adt', module.ADT_TOOL)
    tool = importlib.util.module_from_spec(tool_spec)
    tool_spec.loader.exec_module(tool)
    nodes = tool.parse_fdt(Path(fdt).read_bytes())
    dram_size = dram_size or tool.describe(nodes)['dram_size']
    count = len(cpu_regs.split(',')) if cpu_regs else sum(1 for path, props in nodes.items()
                                                          if path.startswith('/cpus/') and props.get('device_type') == b'cpu\0')
    cpu_types = (cpu_types or default_cpu_types(count)).upper()
    if len(cpu_types) != count or set(cpu_types) - {'E', 'P'}:
        raise SystemExit(f'--cpu-types {cpu_types!r}: one E or P for each of the {count} CPUs started')
    os.environ['MACOS_CPU_TYPES'] = cpu_types   # read by run-macos-vm.py's make_adt: each cpu node's cluster-type
    print(f'CPU cluster types: {cpu_types}', flush=True)
    module.make_adt(Path(fdt), hex(dram_size & ~0x1fffff), unique_chip_id, Path(output), cpu_regs=cpu_regs)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--workspace', type=Path, required=True, help='the macOS-DroidVM checkout (setup-env.py sources done)')
    parser.add_argument('--fdt', type=Path, required=True, help='the VM FDT: vm run --dump-device-tree')
    parser.add_argument('--dram-size', type=lambda value: int(value, 0), default=None,
                        help='guest RAM the kernel may use (default: the FDT /memory region, 2 MiB aligned)')
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--unique-chip-id', default='47554e5941480001')
    parser.add_argument('--cpu-regs', default='0', help='FDT CPU reg values to start (default: the boot CPU only)')
    parser.add_argument('--cpu-types', default=None, help='cluster type of each CPU started, E or P (default: half E, then P)')
    parser.add_argument('--root-uuid', default=os.environ.get('MACOS_ROOT_UUID', '00000000-0000-0000-0000-000000000000'),
                        help='the System volume UUID (disk.json); a placeholder is enough before the root disk exists')
    args = parser.parse_args()
    module = load(args.workspace, args.root_uuid)
    make(module, args.fdt, args.output, args.dram_size, args.unique_chip_id, args.cpu_regs, args.cpu_types)


if __name__ == '__main__':
    main()
