"""Builds the release files for all boards into dist/<version>/.

Per board three files:
  wmbusscope-<version>-<board>-komplett.bin  at 0x0       first install (bootloader, partitions,
                                                          firmware; erases the settings in NVS)
  wmbusscope-<version>-<board>-firmware.bin  at 0x10000   update, settings are kept
  wmbusscope-<version>-<board>-web.bin       at the web   web interface (LittleFS)
                                             partition
plus SHA256SUMS.txt and FLASHEN.txt with the esptool commands.

Flash mode, frequency and size are taken from PlatformIO's own upload command, so the files
behave exactly like `pio run -t upload`.

    python tools/build_web.py
    python tools/make_release.py [--env heltec_v4_sx1262 ...]
"""
import argparse, hashlib, os, re, shutil, struct, subprocess, sys

ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
PIO = os.path.expanduser(r"~\.platformio\penv\Scripts\pio.exe") if os.name == "nt" else "pio"
PY = os.path.expanduser(r"~\.platformio\penv\Scripts\python.exe") if os.name == "nt" else sys.executable
ESPTOOL = os.path.expanduser(os.path.join("~", ".platformio", "packages", "tool-esptoolpy", "esptool.py"))
BOARDS = {  # env -> (file name part, description, test status)
    "t3_v1_6_sx1276": ("t3-v1.6", "LILYGO T3 LoRa32 V1.6 / V1.6.1 (SX1276)", "im Dauerbetrieb getestet"),
    "heltec_v4_sx1262": ("heltec-v4", "Heltec WiFi LoRa 32 V4 (SX1262)", "im Dauerbetrieb getestet"),
    "heltec_v4_fbh": ("heltec-v4-fbh", "Heltec WiFi LoRa 32 V4 + FHZ-Monitor-Platine (Fußbodenheizung)", "nicht auf Hardware getestet"),
    "t3_v1_3_sx1276": ("t3-v1.3", "LILYGO T3 V1.3 (SX1276)", "nicht auf Hardware getestet"),
    "ttgo_lora32_v1_0_sx1276": ("lora32-v1.0", "TTGO LoRa32 V1.0 (SX1276)", "nicht auf Hardware getestet"),
    "ttgo_lora32_v2_0_sx1276": ("lora32-v2.0", "TTGO LoRa32 V2.0 (SX1276)", "nicht auf Hardware getestet"),
    "t3_v1_6_tcxo_sx1276": ("t3-v1.6-tcxo", "LILYGO T3 V1.6.1 TCXO (SX1276)", "nicht auf Hardware getestet"),
    "t3_s3_sx1262": ("t3-s3-sx1262", "LILYGO T3-S3 V1.x (SX1262)", "nicht auf Hardware getestet"),
    "t3_s3_sx1276": ("t3-s3-sx1276", "LILYGO T3-S3 V1.x (SX1276)", "nicht auf Hardware getestet"),
    "heltec_v3_sx1262": ("heltec-v3", "Heltec WiFi LoRa 32 V3 / V3.1 / V3.2 (SX1262)", "nicht auf Hardware getestet"),
    "heltec_v2_sx1276": ("heltec-v2", "Heltec WiFi LoRa 32 V2 / V2.1 (SX1276)", "nicht auf Hardware getestet"),
    "heltec_v1_sx1276": ("heltec-v1", "Heltec WiFi LoRa 32 V1 (SX1276)", "nicht auf Hardware getestet"),
}


def run(args, check=True):
    r = subprocess.run(args, cwd=ROOT, capture_output=True, text=True, encoding="utf-8", errors="replace")
    if check and r.returncode != 0:
        sys.exit(f"failed: {' '.join(args)}\n{r.stdout[-3000:]}\n{r.stderr[-3000:]}")
    return r


def version():
    m = re.search(r'-DMS_FW_VERSION=\\"([^"\\]+)\\"', open(os.path.join(ROOT, "platformio.ini"), encoding="utf-8").read())
    return m.group(1)


def flash_args(env):
    """chip, mode, freq, size and the extra images (offset, path) from PlatformIO's upload command."""
    dry = [PIO, "run", "-e", env, "-t", "upload", "-v", "--upload-port", "COM_NONE"]
    r = run(dry, check=False)
    line = next((l for l in (r.stdout + r.stderr).splitlines() if "write_flash" in l), None)
    if not line:
        # Boards with native USB (T3-S3) first reset via a 1200 baud touch and wait for the port
        # to come back; that aborts on the dummy port before the esptool command is printed. Retry
        # with both switched off in platformio.ini (empty value = off, PlatformIO tests the string
        # for truth) and restore the file afterwards. A separate config via `pio run -c` breaks
        # the build of firmware.bin.
        ini_path = os.path.join(ROOT, "platformio.ini")
        with open(ini_path, "rb") as f:
            original = f.read()
        head = f"[env:{env}]".encode()
        off = b"\nboard_upload.use_1200bps_touch =\nboard_upload.wait_for_upload_port ="
        try:
            with open(ini_path, "wb") as f:
                f.write(original.replace(head, head + off, 1))
            # Build first without -v: SCons fails to print the firmware.bin step verbosely when
            # the changed options force it to run again.
            run([PIO, "run", "-e", env])
            r = run(dry, check=False)
        finally:
            with open(ini_path, "wb") as f:
                f.write(original)
        # The restored configuration clears the build folder again; rebuild so the images exist.
        run([PIO, "run", "-e", env])
        line = next((l for l in (r.stdout + r.stderr).splitlines() if "write_flash" in l), None)
    if not line:
        sys.exit(f"{env}: upload command not found")
    chip = re.search(r"--chip (\S+)", line).group(1)
    mode = re.search(r"--flash_mode (\S+)", line).group(1)
    freq = re.search(r"--flash_freq (\S+)", line).group(1)
    size = re.search(r"--flash_size (\S+)", line).group(1)
    # paths with spaces are quoted, the others are not
    images = [(o, q or p) for o, q, p in
              re.findall(r'(0x[0-9a-fA-F]+)\s+(?:"([^"]+\.bin)"|(\S+\.bin))', line.split("write_flash", 1)[1])]
    offsets = sorted(int(o, 16) for o, _ in images)
    if not offsets or offsets[0] > 0x1000 or 0x10000 not in offsets or len(images) < 4:
        sys.exit(f"{env}: unexpected image list {images}")
    return chip, mode, freq, size, images


def fs_offset(env):
    """Offset of the last spiffs-type data partition (where uploadfs writes the web interface)."""
    data = open(os.path.join(ROOT, ".pio", "build", env, "partitions.bin"), "rb").read()
    off = None
    for i in range(0, len(data), 32):
        magic, ptype, sub, o, _size = struct.unpack_from("<HBBII", data, i)
        if magic != 0x50AA:
            break
        if ptype == 1 and sub == 0x82:
            off = o
    return off


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--env", nargs="*", default=list(BOARDS))
    a = ap.parse_args()
    ver = version()
    out = os.path.join(ROOT, "dist", ver)
    shutil.rmtree(out, ignore_errors=True)
    os.makedirs(out)
    howto = [f"wMBusScope {ver}: Firmware flashen", "",
             "Werkzeug: esptool (python -m pip install esptool) oder im Browser https://espressif.github.io/esptool-js/",
             "COMx durch den Port des Boards ersetzen.", ""]
    for env in a.env:
        name, desc, status = BOARDS[env]
        print(f"== {env}")
        run([PIO, "run", "-e", env])
        chip, mode, freq, size, images = flash_args(env)
        # after flash_args: a changed configuration makes PlatformIO clear the build folder
        run([PIO, "run", "-e", env, "-t", "buildfs"])
        build = os.path.join(ROOT, ".pio", "build", env)
        app = next(p for o, p in images if int(o, 16) == 0x10000)
        base = f"wmbusscope-{ver}-{name}"
        full = os.path.join(out, base + "-komplett.bin")
        run([PY, ESPTOOL, "--chip", chip, "merge_bin", "-o", full, "--flash_mode", mode, "--flash_freq", freq,
             "--flash_size", size] + [x for o, p in images for x in (o, p)])
        boot = min(int(o, 16) for o, _ in images)
        with open(full, "rb") as f:
            f.seek(boot)
            if f.read(1) != b"\xe9":  # ESP image magic: the bootloader must be in the merged file
                sys.exit(f"{env}: no bootloader at 0x{boot:x} in {full}")
        shutil.copy(app, os.path.join(out, base + "-firmware.bin"))
        shutil.copy(os.path.join(build, "littlefs.bin"), os.path.join(out, base + "-web.bin"))
        fs = fs_offset(env)
        howto += [f"{desc}, {status}", f"  Erstinstallation (setzt alle Einstellungen zurück):",
                  f"    python -m esptool --chip {chip} --baud 921600 write_flash 0x0 {base}-komplett.bin 0x{fs:x} {base}-web.bin",
                  f"  Update (Einstellungen und Zähler bleiben):",
                  f"    python -m esptool --chip {chip} --baud 921600 write_flash 0x10000 {base}-firmware.bin 0x{fs:x} {base}-web.bin", ""]
    open(os.path.join(out, "FLASHEN.txt"), "w", encoding="utf-8", newline="\n").write("\n".join(howto))
    sums = []
    for f in sorted(os.listdir(out)):
        if f.endswith(".bin"):
            sums.append(f"{hashlib.sha256(open(os.path.join(out, f), 'rb').read()).hexdigest()}  {f}")
    open(os.path.join(out, "SHA256SUMS.txt"), "w", newline="\n").write("\n".join(sums) + "\n")
    for f in sorted(os.listdir(out)):
        print(f"{os.path.getsize(os.path.join(out, f)):>10}  {f}")


if __name__ == "__main__":
    main()
