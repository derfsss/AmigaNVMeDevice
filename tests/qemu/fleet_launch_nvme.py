"""
launch_nvme.py -- boot a fleet QEMU target with an NVMe controller and the
nvme.device driver injected, using the target's own fleet ports so the
amiga-fleet MCP tools (exec_cmd, fs_upload, sys_*) work against it.

    launch_nvme.py <target> [--driver PATH] [--two-ctrl] [--config PATH]
                            [--kickstart PATH] [--no-nvme]

Writes a temp copy of the machine's kyvos config.json (with the NVMe
device, headless display, serial-to-file and the injected kickstart) to
Temp/AmigaNVMeDevice/fleetcfg/<target>/config.json for the record, and
launches QEMU from the fleet's own build_cmdline() argv transformed the
same way.  Prints the serial log path, the MCPd port and the PID.
"""
import argparse, json, os, shutil, subprocess, sys, zipfile
from pathlib import Path

HOST_SRC = r"C:/msys64/home/rich_/Projects/MCP-AmigaOS4/host/src"
AQT      = r"C:/msys64/home/rich_/Projects/AmigaQemuTests"
PROJECT  = r"C:/msys64/home/rich_/Projects/AmigaNVMeDevice"
OUT      = Path(r"C:/msys64/home/rich_/Temp/AmigaNVMeDevice/fleetcfg")
IMG      = r"E:/Emulators/QEMU/QEMU_Machines"

sys.path.insert(0, HOST_SRC)
sys.path.insert(0, AQT)
from amiga_fleet_mcp.config import load_config          # noqa: E402
from amiga_fleet_mcp.qemu import build_cmdline          # noqa: E402
from lib.kickstart import inject_files                  # noqa: E402

NVME_ONE = [
    "-drive", f"file={IMG}/nvme.raw,if=none,id=nvme0,format=raw",
    "-device", "nvme,drive=nvme0,serial=amiga-nvme-0",
]
NVME_TWO = NVME_ONE + [
    "-device", "nvme,id=nvmectl1,serial=amiga-nvme-1",
    "-drive", f"file={IMG}/nvme_4k.raw,if=none,id=nvme1ns1,format=raw",
    "-device", "nvme-ns,drive=nvme1ns1,bus=nvmectl1,logical_block_size=4096,physical_block_size=4096",
    "-drive", f"file={IMG}/nvme_ns2.raw,if=none,id=nvme1ns2,format=raw",
    "-device", "nvme-ns,drive=nvme1ns2,bus=nvmectl1",
]


def inject(zip_src: Path, zip_dst: Path, driver: str):
    shutil.copyfile(zip_src, zip_dst)
    cfg = json.load(open(f"{AQT}/config/projects/AmigaNVMeDevice.json"))
    inject_files(str(zip_dst), [{"src": driver, "dst": "Kickstart/nvme.device"}],
                 PROJECT, diskboot_entries=cfg.get("diskboot_config_entries"),
                 kicklayout_modules=cfg.get("kicklayout_modules"))
    return zipfile.ZipFile(zip_dst).getinfo("Kickstart/nvme.device").file_size


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("target")
    ap.add_argument("--driver", default="build/nvme.device.debug")
    ap.add_argument("--two-ctrl", action="store_true")
    ap.add_argument("--no-nvme", action="store_true")
    ap.add_argument("--config", help="override the target's kyvos config.json")
    ap.add_argument("--kickstart", help="override the kickstart zip to inject into")
    a = ap.parse_args()

    cfg = load_config()
    t = cfg.targets[a.target]
    kyvos_path = Path(a.config or t.qemu_config)
    out = OUT / a.target
    out.mkdir(parents=True, exist_ok=True)

    argv, ports = build_cmdline(Path(cfg.paths.qemu_binary), kyvos_path, t, headless=True)
    serial_log = out / "serial.log"
    pidfile    = out / "qemu.pid"

    # --- locate the kickstart zip in the argv and inject the driver ---
    zip_src = Path(a.kickstart) if a.kickstart else None
    new_argv = list(argv)
    for i, arg in enumerate(new_argv):
        if arg == "-initrd" and zip_src is None:
            zip_src = Path(new_argv[i + 1])
        if arg.startswith("loader,") and "file=" in arg and zip_src is None:
            zip_src = Path(arg.split("file=", 1)[1])
    injected = None
    if zip_src and not a.no_nvme:
        zip_dst = out / "kickstart_nvme.zip"
        injected = inject(zip_src, zip_dst, a.driver)
        for i, arg in enumerate(new_argv):
            if arg == "-initrd":
                new_argv[i + 1] = str(zip_dst)
            if arg.startswith("loader,") and "file=" in arg:
                new_argv[i] = arg.split("file=", 1)[0] + "file=" + str(zip_dst)

    # --- serial to file, drop the pidfile, add nvme + snapshot ---
    for i, arg in enumerate(new_argv):
        if arg == "-serial":
            new_argv[i + 1] = f"file:{serial_log}"
        # A read-write VVFAT share cannot coexist with -snapshot; make it
        # read-only for the test boot.
        if "fat:rw:" in arg:
            new_argv[i] = arg.replace("fat:rw:", "fat:")
        # The GL VirtIO GPU needs a GL-capable display; headless boots
        # use the plain VirtIO GPU instead (irrelevant to the NVMe test).
        if arg.startswith("virtio-gpu-gl-pci"):
            new_argv[i] = "virtio-gpu-pci"
    if not a.no_nvme:
        new_argv += NVME_TWO if a.two_ctrl else NVME_ONE
    new_argv += ["-snapshot", "-pidfile", str(pidfile)]

    # --- record a kyvos-style temp config.json mirroring the changes ---
    kyvos = json.load(open(kyvos_path))
    ky = dict(kyvos)
    ky["args"] = dict(kyvos["args"])
    if zip_src and injected:
        ky["args"]["loader"] = ky["args"].get("loader", "").replace(str(zip_src).replace("/", "\\"), str(out / "kickstart_nvme.zip")).replace(str(zip_src), str(out / "kickstart_nvme.zip"))
    ky["args"]["serial"]  = f"-serial file:{serial_log}"
    ky["args"]["display"] = "-display none"
    ky["args"]["customargs"] = (ky["args"].get("customargs", "") + " " +
                                " ".join(NVME_TWO if a.two_ctrl else NVME_ONE) + " -snapshot").strip()
    ky["args"]["pidfile"] = f'-pidfile "{pidfile}"'
    for k, v in list(ky["args"].items()):
        if isinstance(v, str) and "fat:rw:" in v:
            ky["args"][k] = v.replace("fat:rw:", "fat:")
        if isinstance(v, str) and "virtio-gpu-gl-pci" in v:
            ky["args"][k] = "-device virtio-gpu-pci"
    ky["_source_config"] = str(kyvos_path)
    ky["_fleet_target"]  = a.target
    json.dump(ky, open(out / "config.json", "w"), indent=1)
    (out / "argv.txt").write_text("\n".join(new_argv))

    if serial_log.exists():
        serial_log.unlink()
    proc = subprocess.Popen(new_argv, cwd=str(Path(cfg.paths.qemu_binary).parent),
                            stdin=subprocess.DEVNULL,
                            stdout=open(out / "qemu_stderr.log", "wb"),
                            stderr=subprocess.STDOUT)
    print(json.dumps({"target": a.target, "pid": proc.pid, "ports": ports,
                      "serial_log": str(serial_log), "kickstart": str(zip_src),
                      "injected_driver_bytes": injected,
                      "config_copy": str(out / "config.json")}, indent=1))
    proc.wait()
    print("qemu exited rc=", proc.returncode)


if __name__ == "__main__":
    main()
