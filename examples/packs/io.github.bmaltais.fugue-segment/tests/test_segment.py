import io
import json
import os
import subprocess
import sys
import weakref
import zipfile
from pathlib import Path

import numpy as np
import pytest
from PIL import Image

import gpu
import segment as sg

FIXTURE = Path(__file__).parent / "fixtures" / "tiny-sam.zip"
SIZE = (100, 80)  # width, height of the test picture


def square_image(path: Path, size=SIZE) -> Path:
    """Black picture with a white square in the middle."""
    image = Image.new("RGB", size, (0, 0, 0))
    w, h = size
    image.paste((255, 255, 255), (w // 4, h // 4, 3 * w // 4, 3 * h // 4))
    image.save(path)
    return path


# the prompts as the person writes them

def test_points_are_numbers_one_pair_per_line_with_any_separator():
    assert sg.parse_coordinates("10 20\n30,40\n\n 50 ; 60.5 \n# a note\n", 2, "Include points") == \
        [[10, 20], [30, 40], [50, 60.5]]


@pytest.mark.parametrize("text, count", [("10", 2), ("1 2 3", 2), ("1 2 3", 4)])
def test_a_line_with_the_wrong_number_of_numbers_names_its_line(text, count):
    with pytest.raises(sg.NodeError) as error:
        sg.parse_coordinates("1 2\n" + text if count == 2 else text, count, "Points")
    assert error.value.code == "prompt_invalid" and "expected" in str(error.value)


def test_text_that_is_not_numbers_is_refused():
    with pytest.raises(sg.NodeError) as error:
        sg.parse_coordinates("10 left", 2, "Include points")
    assert error.value.code == "prompt_invalid" and "line 1" in str(error.value)


def test_a_box_is_put_in_order_whatever_corner_comes_first():
    prompts = sg.parse_prompts("", "", "90 70, 10 20", SIZE)
    assert prompts["boxes"] == [(10, 20, 90, 70)] and prompts["include"] == []


def test_several_boxes_are_several_objects_one_per_line():
    prompts = sg.parse_prompts("", "", "1 1 5 5\n\n20 20 10 10", SIZE)
    assert prompts["boxes"] == [(1, 1, 5, 5), (10, 10, 20, 20)]
    assert [o["box"] for o in sg.objects(prompts)] == [(1, 1, 5, 5), (10, 10, 20, 20)]


def test_points_go_with_one_object_so_several_boxes_refuse_them():
    for args in (("5 5", "", "1 1 9 9\n2 2 8 8"), ("", "5 5", "1 1 9 9\n2 2 8 8")):
        with pytest.raises(sg.NodeError) as error:
            sg.parse_prompts(*args, SIZE)
        assert error.value.code == "prompt_invalid" and "one box" in str(error.value)


def test_something_to_segment_is_needed():
    for args in (("", "", ""), ("", "5 5", "")):  # nothing, or only a point to leave out
        with pytest.raises(sg.NodeError) as error:
            sg.parse_prompts(*args, SIZE)
        assert error.value.code == "prompt_missing"


def test_a_point_outside_the_picture_says_the_size():
    with pytest.raises(sg.NodeError) as error:
        sg.parse_prompts("101 5", "", "", SIZE)
    assert error.value.code == "prompt_outside" and "100 x 80" in str(error.value)


def test_a_box_with_no_area_is_refused():
    for box in ("10 10 10 50", "1 1 5 5\n7 7 7 9"):
        with pytest.raises(sg.NodeError) as error:
            sg.parse_prompts("", "", box, SIZE)
        assert error.value.code == "prompt_invalid"


# the decoder's input

def test_decoder_prompts_put_the_box_first_then_include_then_exclude_in_model_space():
    prompts = sg.parse_prompts("50 40", "10 20", "0 0 100 80", SIZE)
    coords, labels = sg.decoder_prompts(sg.objects(prompts)[0], SIZE)
    assert coords.shape == (1, 4, 2) and labels.shape == (1, 4)
    assert labels[0].tolist() == [2, 3, 1, 0]
    np.testing.assert_allclose(coords[0], [[0, 0], [1024, 1024], [512, 512], [102.4, 256]], rtol=1e-5)


def test_decoder_prompts_with_one_point_have_no_padding_point():
    coords, labels = sg.decoder_prompts(sg.objects(sg.parse_prompts("50 40", "", "", SIZE))[0], SIZE)
    assert coords.shape == (1, 1, 2) and labels.tolist() == [[1.0]]


# which of the model's masks is the object of a box

BOX = (20, 20, 80, 60)  # in a 100 x 80 picture, whose maps are 80 x 100 here: a cell is a pixel


def maps(*areas):
    """One logit map for each area (a list of x1, y1, x2, y2 that are in the mask, "-" before one takes it out again)."""
    out = np.full((len(areas), 80, 100), -5.0, np.float32)
    for m, parts in zip(out, areas):
        for sign, (x1, y1, x2, y2) in parts:
            m[y1:y2, x1:x2] = sign
    return out


OBJECT = [(5, (32, 28, 68, 52))]
PART = [(5, (40, 30, 50, 40))]
AROUND = [(5, BOX), (-5, (32, 28, 68, 52))]  # the background inside the box, the object left out
WHOLE_BOX = [(5, BOX)]


class Asked(sg.Runner):
    """A runner whose decoder gives the answers it was made with, and keeps the prompts it was asked."""

    def __init__(self, *answers):
        super().__init__()
        self.answers, self.asked = list(answers), []

    def decode(self, prompts, size, embedding):
        self.asked.append(prompts)
        masks, scores = self.answers[len(self.asked) - 1]
        return masks, np.asarray(scores, np.float32)

    def picked(self, positive="", negative="", box="20 20 80 60"):
        return self.look(sg.objects(sg.parse_prompts(positive, negative, box, SIZE))[0], SIZE, {})


def test_the_background_around_an_object_weighs_less_than_the_object_and_a_filled_box_weighs_full():
    weight = sg.weights(maps(OBJECT, AROUND, WHOLE_BOX), BOX, SIZE)
    assert weight[0] == 1 and weight[2] == 1 and weight[1] < 0.2  # a button fills its box to the rim


def test_an_object_the_picture_cuts_off_is_not_the_background():
    weight = sg.weights(maps([(5, (0, 66, 100, 80))]), (0, 40, 100, 80), SIZE)  # along the bottom edge, up to both sides
    assert weight[0] == 1


def test_a_box_takes_the_object_and_not_the_better_scored_background():
    runner = Asked((maps(AROUND, OBJECT, PART), [0.95, 0.7, 0.4]))
    assert runner.picked()[40, 50] > 0 and len(runner.asked) == 1


def test_a_box_whose_masks_are_all_background_is_asked_again_with_its_centre():
    runner = Asked((maps(AROUND, AROUND, AROUND), [0.9, 0.8, 0.7]), (maps(PART, OBJECT, AROUND), [0.3, 0.8, 0.9]))
    got = runner.picked()
    assert got[30, 34] > 0 and got[22, 22] < 0
    assert runner.asked[0]["include"] == [] and runner.asked[1]["include"] == [[50, 40]] and runner.asked[1]["box"] == BOX


def test_the_best_scored_of_the_masks_that_can_be_the_object_is_taken():
    assert Asked((maps(PART, OBJECT, WHOLE_BOX), [0.5, 0.8, 0.7])).picked()[30, 34] > 0


def test_points_take_the_best_scored_mask_whatever_it_covers_also_with_a_box():
    for prompts in ({"positive": "50 40", "box": ""}, {"positive": "50 40"}, {"negative": "5 5"}):
        runner = Asked((maps(AROUND, OBJECT, PART), [0.95, 0.7, 0.4]))
        assert runner.picked(**prompts)[40, 50] < 0 and len(runner.asked) == 1


def test_a_box_fills_a_hole_the_model_is_unsure_of_and_not_one_it_is_sure_of():
    masks = maps([(5, (32, 28, 68, 52)), (-0.4, (36, 32, 40, 36)), (-5, (60, 32, 64, 36)), (-0.4, (66, 50, 68, 52))])
    got = Asked((masks, [0.9])).picked()
    assert got[33, 37] > 0  # unsure, with the object all around it
    assert got[33, 61] < 0 and got[51, 67] < 0  # sure of it; open to the outside at a corner
    big = Asked((maps([(5, (32, 28, 68, 52)), (-0.4, (40, 32, 60, 48))]), [0.9])).picked()
    assert big[40, 50] < 0  # a large one is the shape of the object


def test_points_leave_the_holes_as_the_model_gave_them():
    masks = maps([(5, (32, 28, 68, 52)), (-0.4, (36, 32, 40, 36))])
    assert np.array_equal(Asked((masks, [0.9])).picked(positive="50 40", box=""), masks[0])


# the GPU

NO_DEVICE = "cuda_call.cc:146 CUDA failure 100: no CUDA-capable device is detected ; GPU=-1 ; expr=cudaSetDevice(info_.device_id);"


class FakeSession:
    def __init__(self, fails=None, providers=(gpu.CUDA, "CPUExecutionProvider")):
        self.fails, self.providers = fails, list(providers)

    def get_providers(self):
        return self.providers

    def run(self, names, feed, options=None):
        if self.fails:
            raise RuntimeError(self.fails)
        return ["answer"]


def session(monkeypatch, device, cuda, available=True, cpu=None):
    """A gpu.Session whose CUDA session is `cuda` (or the error it raises), and `cpu` the processor's, and what a run says."""
    import onnxruntime as ort

    def start(*args, **kwargs):
        if isinstance(cuda, Exception):
            raise cuda
        return cuda

    def on_cpu(model, device, name):
        if isinstance(cpu, Exception):
            raise cpu
        return cpu or FakeSession(providers=["CPUExecutionProvider"])

    said = []
    monkeypatch.setattr(ort, "get_available_providers", lambda: ([gpu.CUDA] if available else []) + ["CPUExecutionProvider"])
    monkeypatch.setattr(ort, "InferenceSession", start)
    monkeypatch.setattr(gpu.onnx_node, "open_session", on_cpu)
    s = gpu.Session(b"model", device, "a.zip")
    gpu.begin(lambda value, words: said.append(words), s)
    return s, said


def test_auto_runs_on_cuda_and_says_nothing(monkeypatch):
    s, said = session(monkeypatch, "auto", FakeSession())
    assert s.run(None, {}) == ["answer"] and s.session.get_providers()[0] == gpu.CUDA and not said


@pytest.mark.parametrize("cuda, available, words", [
    (None, False, "needs the NVIDIA driver"),  # the CPU build of ONNX Runtime
    (FakeSession(providers=["CPUExecutionProvider"]), True, "needs the NVIDIA driver"),  # the GPU build without CUDA's libraries
    (RuntimeError(NO_DEVICE), True, "no CUDA-capable device is detected"),
    (RuntimeError("Failed to allocate memory for requested buffer"), True, "no memory left")])
def test_auto_without_a_usable_gpu_runs_on_the_processor_and_says_why(monkeypatch, cuda, available, words):
    s, said = session(monkeypatch, "auto", cuda, available)
    assert s.run(None, {}) == ["answer"] and s.session.get_providers() == ["CPUExecutionProvider"]
    assert len(said) == 1 and words in said[0] and "on the processor" in said[0]


def test_every_run_says_why_it_is_on_the_processor_once(monkeypatch):
    s, said = session(monkeypatch, "auto", RuntimeError(NO_DEVICE))
    other, _ = session(monkeypatch, "auto", RuntimeError(NO_DEVICE))
    second = []
    gpu.begin(lambda value, words: second.append(words), s, other)  # a later run of the same worker: an encoder and a decoder
    assert len(said) == 1 and second == said


def test_a_worker_s_second_run_says_it_too(tmp_path, monkeypatch):
    import onnxruntime as ort

    monkeypatch.setattr(ort, "get_available_providers", lambda: ["CPUExecutionProvider"])
    request, _ = run_request(tmp_path, FIXTURE, positive="50 40", device="auto")
    runner, runs = sg.Runner(), []
    for _ in range(2):
        runs.append([])
        runner.run(request, lambda value, words: runs[-1].append(words))
    assert [sum("on the processor" in words for words in run) for run in runs] == [1, 1]


@pytest.mark.parametrize("error, words", [
    ("bfc_arena.cc: Failed to allocate memory for requested buffer of size 1", "no memory left"),
    ("CUDA failure 2: out of memory ; GPU=0", "no memory left"),
    ("CUDNN failure 5003: CUDNN_STATUS_INTERNAL_ERROR_DEVICE_ALLOCATION_FAILED", "no memory left"),
    ("CUDNN failure 5000: CUDNN_STATUS_EXECUTION_FAILED", "CUDNN_STATUS_EXECUTION_FAILED")])
def test_auto_goes_on_on_the_processor_when_the_gpu_fails_in_a_run(monkeypatch, error, words):
    s, said = session(monkeypatch, "auto", FakeSession(error))
    assert not said and s.run(None, {}) == ["answer"] and words in said[0]
    assert s.run(None, {}) == ["answer"] and len(said) == 1  # and stays there


def test_the_processor_s_own_error_of_a_run_is_not_hidden(monkeypatch):
    s, _ = session(monkeypatch, "auto", FakeSession("Unexpected input data type"), cpu=FakeSession("Unexpected input data type", ["CPUExecutionProvider"]))
    with pytest.raises(RuntimeError):
        s.run(None, {})


def test_the_gpu_s_session_is_gone_before_the_processor_s_is_made(monkeypatch):
    cuda = FakeSession("CUDA failure 2: out of memory")
    alive = weakref.ref(cuda)
    s, _ = session(monkeypatch, "auto", cuda)
    monkeypatch.undo()
    held = []
    monkeypatch.setattr(gpu.onnx_node, "open_session", lambda *a: held.append(alive()) or FakeSession(providers=["CPUExecutionProvider"]))
    del cuda
    s.run(None, {})
    assert held == [None]


@pytest.mark.parametrize("cuda, available, cpu, code", [
    (None, False, None, "gpu_unavailable"), (FakeSession(providers=["CPUExecutionProvider"]), True, None, "gpu_unavailable"),
    (RuntimeError(NO_DEVICE), True, None, "gpu_unavailable"), (RuntimeError("out of memory"), True, None, "out_of_memory"),
    (RuntimeError("Protobuf parsing failed"), True, sg.NodeError("model_invalid", "a.zip could not be loaded"), "model_invalid")])
def test_cuda_asked_for_and_not_there_is_an_error(monkeypatch, cuda, available, cpu, code):
    with pytest.raises(sg.NodeError) as error:
        session(monkeypatch, "cuda", cuda, available, cpu)
    assert error.value.code == code and (code == "model_invalid" or "Set Device to Auto or CPU" in str(error.value))


@pytest.mark.parametrize("fails, code", [("out of memory", "out_of_memory"), (NO_DEVICE, "gpu_unavailable")])
def test_cuda_asked_for_and_failing_in_a_run_is_an_error(monkeypatch, fails, code):
    s, _ = session(monkeypatch, "cuda", FakeSession(fails))
    with pytest.raises(sg.NodeError) as error:
        s.run(None, {})
    assert error.value.code == code
    later = []
    gpu.begin(lambda value, words: later.append(words), s)
    assert later == []  # it is still on the GPU


def test_the_processor_is_never_asked_for_a_gpu(monkeypatch):
    s, said = session(monkeypatch, "cpu", RuntimeError("asked"))
    assert s.run(None, {}) == ["answer"] and not said


def test_a_provider_that_cannot_start_prints_nothing_of_onnx_runtime_s_on_stdout(monkeypatch, capfd):
    """The real InferenceSession: with its own fallback on it prints "EP Error" on stdout, which is the command protocol."""
    import onnxruntime as ort

    real = ort.InferenceSession._create_inference_session

    def start(self, providers, *rest, **kw):
        if any((p[0] if isinstance(p, tuple) else p) == gpu.CUDA for p in providers or []):
            self._fallback_providers = ["CPUExecutionProvider"]  # as the real one has set by then
            raise RuntimeError(NO_DEVICE)
        return real(self, providers, *rest, **kw)

    monkeypatch.setattr(ort.InferenceSession, "_create_inference_session", start)
    monkeypatch.setattr(ort, "get_available_providers", lambda: [gpu.CUDA, "CPUExecutionProvider"])
    said = []
    encoder, _ = sg.read_bundle(FIXTURE)
    s = gpu.Session(encoder, "auto", "a.zip")
    gpu.begin(lambda value, words: said.append(words), s)
    assert s.session.get_providers() == ["CPUExecutionProvider"] and "no CUDA-capable device is detected" in said[0]
    with pytest.raises(sg.NodeError) as error:
        gpu.Session(encoder, "cuda", "a.zip")
    assert error.value.code == "gpu_unavailable"
    assert capfd.readouterr().out == ""


@pytest.mark.parametrize("node", ["segment/segment.py", "find-by-text/find_by_text.py"])
def test_what_a_library_prints_on_stdout_does_not_reach_the_protocol(tmp_path, node):
    pack = Path(sg.__file__).parent.parent
    (tmp_path / "node.json").write_text('{"runtime": {"mode": "persistent"}}')
    script = (f"import sys, os; sys.path.insert(0, {str((pack / node).parent)!r}); import {Path(node).stem} as n\n"
              "def run(self, request, say):\n    print('*** EP Error ***', flush=True); os.write(1, b'raw'); say(0.5, 'half')\n"
              "    if request['id'] == 'b': raise MemoryError\n    return {'_stats': {}}\n"
              "n.Runner.run = run; sys.exit(n.main())")
    lines = "".join(json.dumps(m) + "\n" for m in ({"op": "run", "id": "a"}, {"op": "run", "id": "b"}, {"op": "shutdown"}))
    done = subprocess.run([sys.executable, "-c", script], input=lines, capture_output=True, text=True, env={**os.environ, "FUGUE_NODE_DIR": str(tmp_path)})
    messages = [json.loads(line) for line in done.stdout.splitlines()]  # fails on any line that is not JSON
    assert [m["op"] for m in messages] == ["ready", "progress", "result", "progress", "error"] and "EP Error" in done.stderr
    assert messages[-1]["code"] == "memory_full"  # not out_of_memory: that makes Fugue drop the picture model


# the mask

def test_to_mask_cuts_the_scaled_up_logits_and_inverts():
    logits = np.full((8, 8), -5.0, np.float32)
    logits[:, :4] = 5.0
    mask = sg.to_mask(logits, (32, 16), invert=False, soft=False)
    a = np.asarray(mask)
    assert mask.size == (32, 16) and mask.mode == "L" and set(np.unique(a)) == {0, 255}
    assert a[8, 2] == 255 and a[8, 30] == 0
    assert np.asarray(sg.to_mask(logits, (32, 16), invert=True, soft=False))[8, 2] == 0


def test_soft_edge_gives_the_sigmoid():
    mask = np.asarray(sg.to_mask(np.zeros((4, 4), np.float32), (4, 4), invert=False, soft=True))
    assert abs(int(mask[0, 0]) - 128) <= 1


# the model bundle

def test_read_bundle_gives_the_two_parts(tmp_path):
    encoder, decoder = sg.read_bundle(FIXTURE)
    assert encoder[:2] and decoder[:2] and encoder != decoder


def test_a_bundle_without_both_parts_or_not_a_zip_is_model_invalid(tmp_path):
    only = tmp_path / "only.zip"
    with zipfile.ZipFile(only, "w") as z:
        z.writestr("a.encoder.onnx", b"x")
    plain = tmp_path / "plain.zip"
    plain.write_bytes(b"not a zip")
    for path in (only, plain):
        with pytest.raises(sg.NodeError) as error:
            sg.read_bundle(path)
        assert error.value.code == "model_invalid"


def run_request(tmp_path, model, **inputs):
    source = square_image(tmp_path / "in.png")
    work = tmp_path / "work"
    work.mkdir(exist_ok=True)
    request = {"protocol": 1, "op": "run", "id": "r1", "work_dir": str(work),
               "inputs": {"image": {"type": "image", "path": str(source), "width": 100, "height": 80},
                          "positive": "", "negative": "", "box": "", "invert": False, "soft": False, "device": "cpu", **inputs}}
    if model is not None:
        request["inputs"]["model"] = {"resource": "x/sam2-model", "path": str(model)}
    return request, work


def mask_of(runner, request, work):
    outputs = runner.run(request, lambda *a: None)
    mask = Image.open(work / outputs["mask"]["path"])
    assert mask.mode == "L" and mask.size == SIZE
    return np.asarray(mask)


def test_a_point_gives_a_mask_around_it_and_the_best_scored_map_is_taken(tmp_path):
    request, work = run_request(tmp_path, FIXTURE, positive="50 40")
    a = mask_of(sg.Runner(), request, work)
    assert a[40, 50] == 255 and a[5, 5] == 0 and a[75, 95] == 0  # maps 1 and 3 are empty: a mask means map 2 was taken


def test_a_box_gives_that_box(tmp_path):
    request, work = run_request(tmp_path, FIXTURE, box="20 10 60 50")
    a = mask_of(sg.Runner(), request, work)
    assert a[30, 40] == 255 and a[30, 90] == 0 and a[70, 40] == 0
    assert 0.9 < (a[10:50, 20:60] == 255).mean()


def test_two_boxes_give_the_union_of_their_objects(tmp_path):
    request, work = run_request(tmp_path, FIXTURE, box="10 10 30 30\n60 40 90 70")
    a = mask_of(sg.Runner(), request, work)
    assert a[20, 20] == 255 and a[55, 75] == 255 and a[50, 40] == 0 and a[75, 10] == 0


def test_an_exclude_point_is_not_taken_for_an_include_point(tmp_path):
    request, work = run_request(tmp_path, FIXTURE, positive="50 40", negative="5 5")
    a = mask_of(sg.Runner(), request, work)
    assert a[40, 50] == 255 and a[5, 5] == 0 and a[75, 95] == 0


def test_invert_flips_the_mask(tmp_path):
    request, work = run_request(tmp_path, FIXTURE, positive="50 40", invert=True)
    a = mask_of(sg.Runner(), request, work)
    assert a[40, 50] == 0 and a[5, 5] == 255


def test_the_picture_is_embedded_once_while_only_the_prompts_change(tmp_path):
    runner = sg.Runner()
    request, _ = run_request(tmp_path, FIXTURE, positive="50 40")
    runner.run(request, lambda *a: None)
    sessions = runner.encoder, runner.decoder
    request["inputs"]["positive"] = "20 20"
    runner.run(request, lambda *a: None)
    assert runner.encoder_runs == 1 and (runner.encoder, runner.decoder) == sessions
    square_image(tmp_path / "in.png", (100, 81))  # another picture, same file name
    request["inputs"]["image"]["height"] = 81
    runner.run(request, lambda *a: None)
    assert runner.encoder_runs == 2


def test_a_missing_model_is_model_missing(tmp_path, monkeypatch):
    monkeypatch.delenv("FUGUE_SAM_MODEL", raising=False)
    request, _ = run_request(tmp_path, None, positive="5 5")
    with pytest.raises(sg.NodeError) as error:
        sg.Runner().run(request, lambda *a: None)
    assert error.value.code == "model_missing"


def test_the_environment_names_a_model_when_the_input_is_unset(tmp_path, monkeypatch):
    monkeypatch.setenv("FUGUE_SAM_MODEL", str(FIXTURE))
    request, work = run_request(tmp_path, None, positive="50 40")
    outputs = sg.Runner().run(request, lambda *a: None)
    assert (work / outputs["mask"]["path"]).exists()


def test_a_prompt_error_comes_before_the_model_is_read(tmp_path):
    request, _ = run_request(tmp_path, tmp_path / "gone.zip")
    with pytest.raises(sg.NodeError) as error:
        sg.Runner().run(request, lambda *a: None)
    assert error.value.code == "prompt_missing"


def test_serve_one_shot_writes_json_lines(tmp_path):
    request, _ = run_request(tmp_path, FIXTURE, positive="50 40")
    out = io.StringIO()
    code = sg.serve(io.StringIO(json.dumps(request)), out, persistent=False)
    lines = [json.loads(line) for line in out.getvalue().splitlines()]
    assert code == 0 and lines[-1]["op"] == "result" and "mask" in lines[-1]["outputs"]
    assert any(line["op"] == "progress" for line in lines[:-1])


def test_serve_reports_a_node_error(tmp_path):
    request, _ = run_request(tmp_path, FIXTURE)
    out = io.StringIO()
    code = sg.serve(io.StringIO(json.dumps(request)), out, persistent=False)
    last = json.loads(out.getvalue().splitlines()[-1])
    assert code == 1 and last["op"] == "error" and last["code"] == "prompt_missing"


def test_serve_persistent_answers_each_run_with_its_id(tmp_path):
    first, _ = run_request(tmp_path, FIXTURE, positive="50 40")
    first["id"] = "a"
    second = dict(first, id="b")
    lines = "\n".join([json.dumps(first), json.dumps(second), json.dumps({"op": "shutdown"})])
    out = io.StringIO()
    code = sg.serve(io.StringIO(lines), out, persistent=True)
    messages = [json.loads(line) for line in out.getvalue().splitlines()]
    assert code == 0 and messages[0] == {"op": "ready"}
    assert [m["id"] for m in messages if m["op"] == "result"] == ["a", "b"]


@pytest.mark.skipif(not os.environ.get("FUGUE_SAM_REAL_MODEL"), reason="set FUGUE_SAM_REAL_MODEL to a real SAM 2.1 bundle (.zip)")
def test_the_real_model_finds_the_square_from_a_point_and_from_a_box(tmp_path):
    source = tmp_path / "in.png"
    image = Image.new("RGB", (200, 150), (25, 25, 25))
    image.paste((230, 60, 60), (60, 40, 140, 110))
    image.save(source)
    truth = np.zeros((150, 200), bool)
    truth[40:110, 60:140] = True
    runner = sg.Runner()
    for prompt in ({"positive": "100 75"}, {"box": "55 35 145 115"}, {"positive": "100 75", "negative": "20 20"}):
        request = {"work_dir": str(tmp_path / "w"), "inputs": {
            "image": {"path": str(source)}, "model": {"path": os.environ["FUGUE_SAM_REAL_MODEL"]},
            "positive": "", "negative": "", "box": "", "device": "cpu", **prompt}}
        outputs = runner.run(request, lambda *a: None)
        got = np.asarray(Image.open(tmp_path / "w" / outputs["mask"]["path"])) > 127
        iou = (got & truth).sum() / (got | truth).sum()
        assert iou > 0.9, (prompt, iou)
