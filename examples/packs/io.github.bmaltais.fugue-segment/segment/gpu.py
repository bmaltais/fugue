"""The GPU half of this pack: an ONNX Runtime session on CUDA that keeps little memory between runs, or on the CPU, said in plain words.

`onnx_node.py` is a file several packs share word for word; this one is this pack's own (Find by Text imports it too)."""
import sys

import onnx_node
from onnx_node import NodeError

CUDA = "CUDAExecutionProvider"
MISSING = ("ONNX Runtime cannot use an NVIDIA GPU here: it needs the NVIDIA driver, CUDA and cuDNN, "
           "in the versions its wheel names (pack README, GPU).")
FULL = "The GPU has no memory left for this."


class Session:
    """`run(names, feed)` of an ONNX Runtime session. Device: `cpu`; `cuda` (an error without it); `auto`, CUDA when it
    can be used, else the CPU, also when the GPU has no memory left in the middle of a run.

    The GPU's memory is given back after each run (what stays is the weights: 0.5 GB for SAM 2.1 tiny, where
    the default keeps 2 GB or more), as the picture model shares the card."""

    def __init__(self, model, device: str, name: str, say):
        self.model, self.name, self.say = model, name, say
        self.device, self.options = device, None
        self.session = None
        if device != "cpu":
            self.session = self._cuda()
        if self.session is None:
            self._cpu()

    def _cuda(self):
        import onnxruntime as ort

        why = MISSING
        if CUDA in ort.get_available_providers():
            options = ort.SessionOptions()
            options.log_severity_level = 4  # a GPU that cannot be used is said below, once
            options.enable_cpu_mem_arena = options.enable_mem_pattern = False
            ort.set_default_logger_severity(4)
            try:
                session = ort.InferenceSession(self.model, options, providers=[
                    (CUDA, {"arena_extend_strategy": "kSameAsRequested"}), "CPUExecutionProvider"])
                if CUDA in session.get_providers():  # without its libraries ONNX Runtime takes the CPU and says so only in its log
                    self.options = ort.RunOptions()
                    self.options.add_run_config_entry("memory.enable_memory_arena_shrinkage", "gpu:0")
                    self.options.log_severity_level = 4
                    return session
            except Exception as error:  # noqa: BLE001  no memory, or not a model (Auto: the CPU session says so)
                why = out_of_memory(error) or f"{self.name} could not be loaded on the GPU: {error}"
        if self.device == "cuda":
            code = "gpu_unavailable" if why is MISSING else "out_of_memory" if why is FULL else "model_invalid"
            raise NodeError(code, why + " Set Device to Auto or CPU to run on the processor.")
        self._tell(why)
        return None

    def _cpu(self):
        self.options = None
        self.session = onnx_node.open_session(self.model, "cpu", self.name)

    def _tell(self, why: str):
        self.say(0.1, f"{why} Running on the processor, which takes longer.")
        print(f"{self.name}: {why} Running on the processor.", file=sys.stderr)

    def run(self, names, feed):
        try:
            return self.session.run(names, feed, self.options)
        except Exception as error:
            why = self.options and out_of_memory(error)
            if not why:
                raise
            if self.device == "cuda":
                raise NodeError("out_of_memory", why + " Set Device to Auto or CPU to run on the processor.") from error
            self.session = None  # its memory first
            self._tell(why)
            self._cpu()
            return self.session.run(names, feed)

    def get_inputs(self):
        return self.session.get_inputs()

    def get_outputs(self):
        return self.session.get_outputs()


def out_of_memory(error: Exception) -> str:
    """Words for an error that means the GPU's memory is taken, else empty."""
    text = str(error).lower()
    return FULL if "allocate memory" in text or "out of memory" in text or "bfc_arena" in text else ""
