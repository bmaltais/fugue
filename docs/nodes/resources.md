# Resources and the GPU

The optional `needs` block says what a node uses. Fugue's scheduler uses it to decide what can run
at once and what to unload.

```json
"needs": {
  "gpu": {"api": "any", "vram_mb": 6000, "exclusive": false, "unified_ok": true},
  "memory_mb": 2000,
  "network": false,
  "files": {"read": ["~/Pictures/references"]},
  "resources": ["fugue/upscale-model"]
}
```

| Field | Meaning |
| --- | --- |
| `gpu.api` | `any`, `cuda` or `vulkan`. Having `gpu` at all makes it a GPU node. |
| `gpu.vram_mb` | Your estimate of GPU memory. |
| `gpu.exclusive` | The node must have the GPU to itself. |
| `gpu.unified_ok` | Works on unified-memory machines. |
| `gpu.parallel` | Opt in to running beside other GPU work. Default false. |
| `memory_mb` | Your estimate of system memory. |
| `network` | The node uses the network. Without it the program has no network at all. |
| `files` | `{"read": [...]}`: folders or files outside its run folder that it may read (absolute, or `~/...`). Fugue refuses secret and system places (`~/.ssh`, any dot folder in the home folder, `/etc`, Fugue's own folders). There is no write grant: a program writes in its work folder and names its files as outputs. `{"characters": true}` beside `read` makes the saved characters' folder (the request's `characters_dir`) readable, read-only, also inside a project; see [`key_paths`](manifest.md#key_paths-folders-in-the-cache-key). |
| `resources` | The [resource types](types.md) it reads. |

- **The estimates are not trusted.** The scheduler measures free memory itself. Report a result's
  `stats.peak_memory_mb` and `peak_vram_mb` so Fugue can refine them.
- A GPU node runs alone on the GPU unless it set `parallel`. GPU nodes wait for each other.
- Pack nodes run on this computer only: a pack's program is installed and trusted here, and Fugue sends it to no host. A node pinned
  to an SSH host, a pod or a paired helper is refused while the person edits (`pack_runs_here_only`), and a workflow's Run on skips it.
- `network`, `files` and `gpu` are the permissions the trust prompt shows, and the sandbox enforces them: a pack's
  program gets only what it declares (spec 6.7.1).
- Say `out_of_memory` as the error code when memory really ran out: Fugue frees a resident model and
  tries once more.
- A persistent program that declares `needs.gpu` is a *resident model* while it runs. Fugue stops
  the least recently used one to make room, never one in the middle of a run.
