"""The GPU half of this pack: an ONNX Runtime session on CUDA that keeps little memory between runs, or on the CPU, said in plain words.

`onnx_node.py` is a file several packs share word for word; this one is this pack's own (Find by Text imports it too)."""
import os
import re
import sys

import onnx_node
from onnx_node import NodeError

CUDA = "CUDAExecutionProvider"
MISSING = ("ONNX Runtime cannot use an NVIDIA GPU here: it needs the NVIDIA driver, CUDA and cuDNN, "
           "in the versions its wheel names (pack README, GPU).")
FULL = "The GPU has no memory left for this."
ADVICE = " Set Device to Auto or CPU to run on the processor."


class Session:
    """`run(names, feed)` of an ONNX Runtime session. Device: `cpu`; `cuda` (an error without it); `auto`, CUDA when it
    can be used, else the CPU, also when the GPU fails in a run. Once on the CPU it stays there as long as the worker lives;
    `why` says what the GPU's trouble was (begin() tells it in each run).

    The GPU's memory is given back after each run (what stays is the weights: 0.5 GB for SAM 2.1 tiny, where
    the default keeps 2 GB or more), as the picture model shares the card."""

    def __init__(self, model, device: str, name: str):
        self.model, self.device, self.name = model, device, name
        self.session = self.options = None
        self.why, self.say = "", lambda *a: None
        if device != "cpu":
            self.session, self.why = self._cuda()
        if self.session is None:
            self._cpu()

    def _cuda(self):
        """The CUDA session, or None and why there is none. `enable_fallback=0`: ONNX Runtime's own fallback prints on stdout."""
        import onnxruntime as ort

        if CUDA not in ort.get_available_providers():
            return None, MISSING
        options = ort.SessionOptions()
        options.log_severity_level = 4  # a GPU that cannot be used is said in the run, not in a log
        options.enable_cpu_mem_arena = options.enable_mem_pattern = False
        ort.set_default_logger_severity(4)
        try:
            session = ort.InferenceSession(self.model, options, enable_fallback=0, providers=[
                (CUDA, {"arena_extend_strategy": "kSameAsRequested"}), "CPUExecutionProvider"])
        except Exception as error:  # noqa: BLE001  no device, no memory, or not a model (the CPU session says that one)
            return None, trouble(error)
        if CUDA not in session.get_providers():  # without its libraries ONNX Runtime takes the CPU and says so only in its log
            return None, MISSING
        self.options = ort.RunOptions()
        self.options.add_run_config_entry("memory.enable_memory_arena_shrinkage", "gpu:0")
        self.options.log_severity_level = 4
        return session, ""

    def _cpu(self):
        self.options = None
        self.session = onnx_node.open_session(self.model, "cpu", self.name)  # a file that is not a model is model_invalid here
        if self.why and self.device == "cuda":
            raise unusable(self.why)
        if self.why:
            print(f"{self.name}: {self.why} Running on the processor.", file=sys.stderr)

    def run(self, names, feed):
        if self.options is None:
            return self.session.run(names, feed)
        try:
            return self.session.run(names, feed, self.options)
        except Exception as error:  # noqa: BLE001
            why = trouble(error)
        if self.device == "cuda":
            raise unusable(why)
        # Outside the except: the error's frames hold the session, and its memory is wanted back before the CPU's is made.
        self.session, self.why = None, why
        self._cpu()
        begin(self.say, self)
        return self.session.run(names, feed)

    def get_inputs(self):
        return self.session.get_inputs()

    def get_outputs(self):
        return self.session.get_outputs()


def begin(say, *sessions):
    """A run of these sessions starts: what they say from here on goes to `say`, and why they are on the processor is said once."""
    for session in sessions:
        session.say = say
    for why in dict.fromkeys(session.why for session in sessions if session.why):
        say(0.1, f"{why} Running on the processor, which takes longer.")


def trouble(error: Exception) -> str:
    """Words for what went wrong on the GPU. FULL when its memory is taken (CUDA's, ONNX Runtime's and cuDNN's words for it)."""
    text = str(error)
    if re.search("out of memory|failed to allocate memory|bfc_arena|device_allocation_failed|alloc_failed", text, re.IGNORECASE):
        return FULL
    found = re.search(r"CU(?:DA|DNN) (?:failure|error) .*?(?= ;|$)", text, re.MULTILINE)
    return f"The NVIDIA GPU cannot be used ({found.group() if found else ' '.join(text.split())[-200:]})."


def unusable(why: str) -> NodeError:
    """The error of Device cuda. out_of_memory makes Fugue drop a resident model and try again (spec 9.3)."""
    return NodeError("out_of_memory" if why is FULL else "gpu_unavailable", why + ADVICE)


class Guarded:
    """A runner whose MemoryError is the computer's: `out_of_memory` would make Fugue drop a model from the GPU for it."""

    def __init__(self, runner):
        self.runner = runner

    def run(self, request, say):
        try:
            return self.runner.run(request, say)
        except MemoryError as error:
            raise NodeError("memory_full", "The computer has no memory left for this.") from error


def main(runner) -> int:
    """Serves the runner. Stdout is the protocol's alone: whatever else prints there goes to the log (stderr)."""
    protocol = os.fdopen(os.dup(1), "w", encoding="utf-8")
    os.dup2(2, 1)
    return onnx_node.serve(sys.stdin, protocol, onnx_node.node_is_persistent(), Guarded(runner))
