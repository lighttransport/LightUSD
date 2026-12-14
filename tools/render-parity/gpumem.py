"""Peak GPU memory of a process tree, sampled while it runs.

  with GpuMemSampler(pid) as s: ...wait...
  s.peak_mib   # max over samples of the tree's total device memory (MiB)

Sources, summed over the tree's processes (each process counts once, as the
largest value any source reports for it):
  * DRM fdinfo (/proc/PID/fdinfo of /dev/dri/* files): drm-memory-vram /
    drm-total-vram (AMD, Intel; graphics and, on recent kernels, compute),
    deduplicated by drm-client-id.
  * amd-smi process --json: per-process VRAM of ROCm/HIP (KFD) clients.
  * nvidia-smi -q -x: used_memory of every compute and graphics process.
Tools that are missing are skipped. Values are device memory only (no host
staging); sampling every --interval seconds can miss short peaks.
"""
import json, os, re, shutil, subprocess, threading, time
import xml.etree.ElementTree as ET


def _children(pid):
    out = []
    try:
        for tid in os.listdir("/proc/%d/task" % pid):
            try:
                with open("/proc/%d/task/%s/children" % (pid, tid)) as f:
                    out += [int(x) for x in f.read().split()]
            except OSError:
                pass
    except OSError:
        pass
    return out


def process_tree(pid):
    seen, todo = set(), [pid]
    while todo:
        p = todo.pop()
        if p in seen:
            continue
        seen.add(p)
        todo += _children(p)
    return seen


_KIB = {"KiB": 1.0 / 1024, "MiB": 1.0, "GiB": 1024.0, "B": 1.0 / (1024 * 1024)}


def fdinfo_vram_mib(pid):
    """Device-local memory of pid's DRM clients (MiB)."""
    clients = {}
    d = "/proc/%d/fd" % pid
    try:
        fds = os.listdir(d)
    except OSError:
        return 0.0
    for fd in fds:
        try:
            if not os.readlink(os.path.join(d, fd)).startswith("/dev/dri/"):
                continue
            with open("/proc/%d/fdinfo/%s" % (pid, fd)) as f:
                text = f.read()
        except OSError:
            continue
        cid = re.search(r"^drm-client-id:\s*(\d+)", text, re.M)
        best = 0.0
        for key in ("drm-total-vram", "drm-memory-vram", "drm-resident-vram",
                    "drm-total-local", "drm-resident-local"):
            m = re.search(r"^%s:\s*(\d+)\s*(\w+)?" % key, text, re.M)
            if m:
                best = max(best, int(m.group(1)) * _KIB.get(m.group(2) or "B", 1.0))
        k = cid.group(1) if cid else (pid, fd)
        clients[k] = max(clients.get(k, 0.0), best)
    return sum(clients.values())


def amd_smi_mib():
    """{pid: VRAM MiB} from amd-smi (KFD clients)."""
    exe = shutil.which("amd-smi")
    if not exe:
        return {}
    try:
        data = json.loads(subprocess.run([exe, "process", "--json"], capture_output=True,
                                         text=True, timeout=10).stdout or "[]")
    except (ValueError, subprocess.SubprocessError, OSError):
        return {}
    out = {}
    for gpu in data if isinstance(data, list) else []:
        for p in gpu.get("process_list", []):
            info = p.get("process_info", p)
            if not isinstance(info, dict) or "pid" not in info:
                continue
            v = info.get("memory_usage", {}).get("vram_mem", {})
            val = v.get("value", 0) if isinstance(v, dict) else v
            unit = v.get("unit", "B") if isinstance(v, dict) else "B"
            out[int(info["pid"])] = out.get(int(info["pid"]), 0.0) + float(val) * _KIB.get(unit, 1.0 / (1024 * 1024))
    return out


def nvidia_smi_mib():
    """{pid: used MiB} for every NVIDIA compute and graphics process."""
    exe = shutil.which("nvidia-smi")
    if not exe:
        return {}
    try:
        root = ET.fromstring(subprocess.run([exe, "-q", "-x"], capture_output=True, text=True,
                                            timeout=10).stdout)
    except (ET.ParseError, subprocess.SubprocessError, OSError):
        return {}
    out = {}
    for p in root.iter("process_info"):
        try:
            pid = int(p.findtext("pid"))
            mem = p.findtext("used_memory") or "0 MiB"
            num, unit = (mem.split() + ["MiB"])[:2]
            out[pid] = out.get(pid, 0.0) + float(num) * _KIB.get(unit, 1.0)
        except (TypeError, ValueError):
            continue
    return out


class GpuMemSampler:
    def __init__(self, pid, interval=0.25):
        self.pid, self.interval = pid, interval
        self.peak_mib, self.samples = 0.0, 0
        self.sources = set()
        self._stop = threading.Event()
        self._t = threading.Thread(target=self._run, daemon=True)

    def sample(self):
        tree = process_tree(self.pid)
        amd = amd_smi_mib()
        nv = nvidia_smi_mib()
        total = 0.0
        for p in tree:
            vals = {"fdinfo": fdinfo_vram_mib(p), "amd-smi": amd.get(p, 0.0),
                    "nvidia-smi": nv.get(p, 0.0)}
            src = max(vals, key=vals.get)
            if vals[src] > 0:
                self.sources.add(src)
            total += vals[src]
        self.peak_mib = max(self.peak_mib, total)
        self.samples += 1
        return total

    def _run(self):
        while not self._stop.is_set():
            self.sample()
            self._stop.wait(self.interval)

    def __enter__(self):
        self._t.start()
        return self

    def __exit__(self, *exc):
        self._stop.set()
        self._t.join()
