# Manifest reference

Two files describe a pack: `pack.json` at its root and one `node.json` in each node's folder.
The full tables are spec [6.1](../spec.md#61-nodejson) to [6.4](../spec.md#64-packjson); this is
what you need to write one.

## `pack.json`

```json
{
  "manifest": 1,
  "id": "io.github.alice.tools",
  "version": "1.2.0",
  "name": "Alice's tools",
  "license": "MIT",
  "source": "https://github.com/alice/fugue-tools",
  "nodes": ["sharpen", "denoise"]
}
```

- `manifest`, `id`, `version`, `name`, `nodes` are required. The id is lowercase reverse-DNS, and
  the folder holding the pack is named after it (`io.github.alice.tools/`).
- `nodes` lists subfolder names, each holding a `node.json`.
- `types` declares port types ([types](types.md)); `settings` declares secrets the pack's nodes read (`[{"name": "token_1", "type": "text", "secret": true, "origin": "required", "label": "Token 1"}]`; `"origin": "required"` makes the person say which address the key may be sent to; the person sets the values under Settings > Packs or with `fugue pack secret set … --origin`, and a node's program gets them in the request's `secrets` object, see [protocol](protocol.md)); `setup` is `{"command": ["uv", "sync"], "description": "…"}`, a command that prepares the pack's
  own environment: it runs in the pack's folder, only after the person has seen the exact
  command and said yes. `catalog/*.json` in the pack lists models to download for its resource
  types, each with its licence shown first ([types](types.md#resource-types-models)).

## `node.json`

```json
{
  "manifest": 1,
  "id": "io.github.alice.tools/sharpen",
  "version": "1.2.0",
  "name": "Sharpen",
  "description": "Unsharp mask.",
  "category": "Image/Filter",
  "runtime": {"kind": "command", "entry": "./sharpen.sh"},
  "inputs": [
    {"name": "image", "type": "image"},
    {"name": "amount", "type": "number", "default": 1.0, "min": 0, "max": 5, "step": 0.1, "widget": "slider"}
  ],
  "outputs": [{"name": "image", "type": "image"}],
  "needs": {"memory_mb": 512}
}
```

| Field | Meaning |
| --- | --- |
| `id` | `<pack id>/<name>`; the name matches the folder. |
| `version` | Semver. A workflow remembers the version it was made with. |
| `category` | Where it sits in the node menu; `/` makes levels. |
| `description`, `keywords`, `aliases` | Search. `aliases` are old ids this node answers to after a rename. |
| `sink` | The node is an end of a graph (it saves or shows something). Default false. |
| `view_only` | Needs `sink`. The sink only shows (Compare Images) and writes nothing. Inside a group such a sink is kept as a plain node when a node that stays reads one of its outputs; any other sink inside a group is dropped, and what read its outputs sees them as empty (spec 5.5). Default false. |
| `shows` | A sink: the inputs it reports as what it shows (`shown` in the events and run.json), by name; empty is all of them. Pause and Choose Images show only the value they hold. |
| `deterministic` | Default true: the same inputs give the same outputs, so a result is cached. Set false when the answer changes (a clock, a counter, the web); Fugue then runs it every time. |
| `runtime` | `{"kind": "command", "entry": "./run.sh"}` plus `mode`, `idle_timeout_s`, `timeout_s` ([persistent](persistent.md), [protocol](protocol.md)) and `key_paths` ([below](#key_paths-folders-in-the-cache-key)). |
| `inputs`, `outputs` | Lists; may be empty. |
| `needs` | [Resources and the GPU](resources.md). |

A manifest that does not validate disables that node, with the reason shown in Settings, Packs
and in `fugue pack list`. It never stops Fugue.

### `key_paths`: folders in the cache key

A node that reads files of its own accord, not through an input, gets a stale result when they change, because the cache key is made
from the inputs. `runtime.key_paths` names folders under the **characters folder** (the one Save Character and Load Character use:
`~/Documents/Fugue/characters`, or the project's own `documents/characters`) whose contents belong in the key:

```json
"runtime": {"kind": "command", "entry": "./refine.py", "key_paths": ["{character}", "{character}/views"]},
"needs": {"files": {"characters": true}}
```

- Each entry is a path relative to the characters folder, `/`-separated. A part is a literal name (letters, digits, spaces, `-`, `_`,
  `.` not first; never `..`) or a whole `{input}`: the text of that input of the node (it must be one of its inputs).
- The value of an `{input}` must be a valid character name (the rule of Save Character: no `/`, `\` or `..`, not empty, 64 characters at
  most). One that is not is an error on that input, before the program starts, and nothing is looked at outside the characters folder.
  The check also shows on the canvas for a written value.
- The key holds a hash of every file under each path (folders are walked, links are not followed): its path, size and modification time.
  A file added, removed or changed under it runs the node again; nothing else does. A path that is not there, or that links out of the
  characters folder, counts as empty. The stamp is path, size and modification time; links are not followed.
- The request carries the characters folder as `characters_dir` (always, see the [protocol](protocol.md)), as its real path (no link in
  it); an `{input}` named by `key_paths` is sent as the checked name (trimmed). `needs.files.characters: true` makes the folder
  readable in the sandbox, read-only, and Fugue makes it first when it is not there. The grant is that folder alone. It may lie in a
  project's root, but not in a denied place (keys, Fugue's config) and it may not hold the output folder; `needs.files.read` still
  refuses anything outside the rules in [resources](resources.md).
- A pack that asks for `needs.files.characters` is asked about again like any other change of `needs`: the trust prompt says "Can read the
  saved characters".

### Inputs

| Field | Meaning |
| --- | --- |
| `name` | Lowercase letters, digits and `_`, starting with a letter. Unique in the node. |
| `type` | A [port type](types.md). |
| `label`, `description` | Shown on the node face and in tooltips. |
| `default` | For `text`, `number` and `boolean`. An input with no default and not `optional` must be given. |
| `optional` | May be unset or unwired; then it is absent from the request. |
| `lazy` | The engine starts what feeds this input only when the node asks for it (`NodeKernel::lazyInputs` for a built-in node; a pack program's lazy inputs are all asked for). Required or optional as declared. A lazy input the node did not ask for is absent from its inputs and its cache key. See spec 3.2 and 3.4. |
| `takes_list` | Only on a single-value `any` input of a built-in node: a list output may be linked into it, and arrives as one value (a list) rather than a one-item list. A Switch side. |
| `list`, `min_items`, `max_items` | A list input and its size limits. |
| `item_label` | A list input's name for one item, with `%1` once for its number from 1 (`"Picture %1"` on Text Encode's references). The canvas labels each linked item's row with it; without one a picture is "Image 1" and anything else the input's label and the number. Only on a list input. See spec 6.1 and 12.6. |
| `min`, `max`, `step`, `integer` | Number limits. A value outside them is `value_out_of_range`. |
| `choices` | Allowed values of a `text` input; it becomes a choice. |
| `widget` | One of the set below. |
| `section`, `advanced` | Group inputs on the node face; `advanced` ones start folded. |
| `internal` | Built-in nodes only. The face draws no row for the input: the node's own controls or a run write it (Pause's `approved`, Choose Images' `picks`). The value is kept in the file and reaches the kernel and the key like any input. |
| `over` | With widget `mask` or `paint`: the name of the `image` input of this node it is painted over. |
| `role` | `"mask"` on an `image` input that takes a mask (a one-channel image, 1 is the part to change). Only marks the port; an image still connects to it. Any other value is an error. |

Widgets come from a fixed set: no pack ships UI code, so every node looks alike.

| `widget` | For |
| --- | --- |
| `spin` (default), `slider` | number |
| `line` (default), `multiline` | text |
| `toggle` | boolean |
| `choice` (default when `choices` is set) | text |
| `file`, `folder` | text: opens the file picker; the value is a path |
| `color` | text: `#rrggbb` or `#rrggbbaa` |
| `mask` | text: a painted mask, the path of a gray PNG in the inputs folder; `over` names the `image` input it is painted over |
| `paint` | text: a painted canvas with layers, the path of an `.ora` file in the inputs folder; `over` names the `image` input it is painted over (the paint window edits it, spec 14.4) |
| `seed` | number: fixed, randomize or increment |

Outputs have `name`, `type`, `label`, `description`, `list`, `optional` and `role` (`"mask"` on an `image` output that holds a mask). A built-in node's output of type `any` has `follows`, a list of its `any` inputs: it takes the type of the first of them that is linked (the If/Else Switch's `value`).

Unknown fields are a warning, not an error. `ui` must be absent.

## `help.md`

Every node has a help page (F1 on the node, **Help** in its menu, `fugue node describe`), made from the
`name`, `description` and each input's and output's `label`, `type`, `default` and `description`, so write
those. An optional `help.md` beside `node.json` is added under **Guide**: when to use the node, common
wiring, pitfalls. Keep it short and use `###` headings. It is Markdown as in a canvas note: no HTML, no
pictures, only web links. At most 16 KB; a symbolic link is ignored.
