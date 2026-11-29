# Run elsewhere

Fugue runs a workflow on your own computer unless you choose otherwise. When a model needs more memory than your
GPU has, or your GPU is busy, the same workflow can run some or all of its AI nodes on another computer: one of
your own machines, or a GPU you rent from RunPod. The models download there, the data between the nodes on that
machine stays there, and the pictures and videos come back to your window.

This page covers choosing where nodes run, each kind of place and how to set it up, what leaves your computer, and
what to do when something goes wrong. The exact rules are in the [spec](../spec.md) (sections 8.2, 8.3, 8.7 and
8.12).

## The places

| Place | What it is | You need | Cost |
| --- | --- | --- | --- |
| **This computer** | The helper on your own GPU. The default. | Nothing more. | None. |
| **SSH host** | Any Linux machine you can ssh into. Fugue starts the helper there for each session over ssh; nothing listens on the network. | Key login, and the helper installed on it. | Your machine. |
| **Paired helper** | A helper that runs all the time as a service on a machine on your tailnet. | Tailscale, systemd, an NVIDIA GPU. | Your machine. |
| **RunPod** | A GPU pod rented from RunPod, which you start and stop. | A RunPod account with credit, and its API key. | Billed per second while the pod is up. |

SSH hosts are new on main: they are not in v0.1.0-test8 or earlier releases. Settings also offers an **Omarchy
host** (the model servers of another machine paired through omarchy-local-ai) and a **Fugue helper** at an address
and key you set up yourself ([helper/README.md](../../helper/README.md#paired-host---serve-http)).

## What moves where

- Only the AI nodes follow the choice: Text Encode, Sampler, VAE Decode, VAE Encode, Upscale with Model and
  Restore Image. Loading a picture, previews, saves and text nodes stay on this computer.
- A machine reads models from its own model folders. One it lacks can be downloaded there when you run (below).
- Between two nodes on the same machine, the intermediate data (conditioning, latents) stays on that machine. When
  the next node runs somewhere else, the data is downloaded or uploaded as needed, on every run. Large inputs go up
  in parts.
- When the machine's helper is the same engine build as your Fugue, the next node's job waits on the machine and
  starts as soon as the one before ends. With another build the nodes run one at a time, and a warning says so.
- Each machine has its own place in the result cache, so the first run on a new machine redoes its nodes.
- There is no fallback. If the place a node should run on is down, the run does not start, and the message says
  which node and which machine.

## Choose where a workflow runs

The run bar shows where the workflow runs: **Automatic**, or a name, with how many nodes are set elsewhere, for
example "RunPod · 1 differs". Press it to open **Where this workflow runs**:

- **Default for AI nodes**: **Automatic** (Fugue picks: this computer, or a machine that has the model), **This
  computer**, or one of your SSH hosts, paired helpers or RunPod services. Each shows whether it is ready, not
  answering or not running. The default applies to the nodes that place can run; the others stay on Automatic.
- **Not on the default:** the nodes set to run somewhere else. Click one to select it and show it.
- With RunPod in use: "RunPod bills while its pod is up."

The choice is saved in the workflow. Get ready shows the same **Default for AI nodes** row, and counts each model
on every place its nodes run.

### One node

Every AI node has a mark on its header that says where it runs; it stands out when the node runs off this computer
or off the workflow's default. Press it, or use **Run on…** in the node's right-click menu or the **Node** menu, to choose:

- **Workflow default (X)**: the node follows the workflow again;
- any place that can run that node: this computer, a host, a RunPod pod, a model server or a cloud service.

With several nodes selected the choice applies to every one that place can run, and Fugue says how many it could
not. When all the selected nodes are set to one place other than the default, the menu ends with **Make X the
workflow default**. A group takes one choice for the nodes inside it.

From the command line, `fugue run flow.fugue --on <name|local|auto>` replaces the workflow's choice for one run.

## Models on the other machine

When a run is placed on a machine that lacks a model, Fugue asks before it starts. The question lists each missing
model with its size, where it comes from and which machine gets it:

- **Download and run** (the default) has the machine download each file itself, checks it against its hash, and
  starts the run when they are all there. **Cancel** stops the downloads; the machine removes the partial file.
- **Version to download** appears when Fugue knows other files of the same model (another quantization). With the
  machine's free memory known, a version that will not fit is marked, and the largest that fits is recommended.
- A model Fugue does not know a source for is listed as "Not on <host>, and Fugue doesn't know where to download
  it". The run cannot start: put the file in the machine's model folder, or run that node somewhere else.

The machine downloads only from pinned Hugging Face sources, over https, into its fetch cache. Get ready also
offers **Get it on <host>** beside **Download here**, to fetch a template's models onto that machine ahead of time.
From the command line, `fugue run flow.fugue --on <host> --fetch-missing` downloads them first; without the flag the run
refuses and lists them.

## RunPod

RunPod rents GPUs by the second. Fugue starts one pod that runs its helper image, uses it as long as you want, and
ends it. Fugue uses RunPod's v2 API only.

### From key to first run

1. Open **Settings** (Ctrl+,) **> Providers**, then **Add a service**, and press **Add** on **RunPod** (under Cloud
   services).
2. **Key:** paste a RunPod API key. **Get a key** opens RunPod's settings page. Give the key read access to pods,
   or the pod's log cannot be shown.
3. **GPU:** Fugue fills in a GPU (the cheapest with at least 24 GB). **Change…** opens **Choose GPUs**: search,
   filter by VRAM and price, sort, and tick the GPUs to try. **Your order** is the order they are tried in until
   one is free; **Recommended** picks the cheapest available GPU with enough memory.
4. **Data center:** **Any data center** lets RunPod place the pod where a chosen GPU is free. **Change…** lists the
   data centers with the stock of your GPUs in each.
5. **Keep models between pods (optional):** a network volume, about $0.07 per GB each month, charged whether or not
   a pod runs. Without one, each new pod downloads its models again. **Make a volume** takes a size, in the data
   center chosen above (not Any), and asks with the monthly price before it creates it. A volume fixes the data center.
6. **Budget per session (USD)** (default 2; 0 is no limit) ends the pod when it has cost that much. **Stop when
   idle (minutes)** (default 10) ends it after that long with no job, while Fugue is open.
7. **Advanced** holds the cloud (**Secure**, the default and needed for volumes, or **Community**: third-party
   hosts, cheaper, no uptime guarantee), the image, the container disk (default 40 GB, lost when the pod ends) and
   the name.
8. Press **Start**. The question lists each GPU it may rent, in order, with its price per hour, and the budget. It
   opens on **Cancel**; press **Start** to go on.
9. **Log** shows what Fugue and RunPod say while the pod boots. RunPod says nothing while it pulls the image, which
   can take minutes. When the pod is ready the row shows its GPU, its price per hour and its cost so far.
10. In your workflow, choose **RunPod** as the **Default for AI nodes** (or for one node) and press **Run**. Say yes
    to the privacy question, then **Download and run** for the models the pod lacks.

A run never starts a pod: a run placed on RunPod with no pod up stops with "Start the RunPod pod first".

### Costs and Stop

- The pod is billed per second from its start until it ends, at the price per hour the Start question showed.
  RunPod needs at least an hour of credit on the account to start one.
- **Stop** ends the pod and its billing. The network volume, and the models on it, are kept. A stopped pod is
  ended, not paused: the next **Start** makes a new pod.
- The budget and the idle time end the pod for you, but only while a Fugue window is open (or when `fugue runpod
  status` runs). With Fugue closed, a pod may keep billing: Stop it when you are done. Quitting Fugue with a pod up asks: **Stop it and quit** (the
  default), or **Keep it running and quit**.
- The network volume costs money each month until you delete it at RunPod.

### From the command line

```sh
fugue runpod gpus           # the GPUs, their prices and stock (in your data center, if set)
fugue runpod datacenters    # the data center ids, with volume support and stock
fugue runpod start          # shows the same question and asks on the terminal
fugue runpod status         # the pod, its cost so far, and any stray pods on the account
fugue runpod stop           # ends it; asks nothing
fugue runpod terminate --pod <id>   # ends a stray pod
```

Each takes `--provider <name>` when you have more than one RunPod service.

## SSH hosts

An SSH host is any Linux machine you can ssh into: a desktop in the next room, a server, a DGX Spark. You can add
as many as you like. Fugue opens an ssh session when a run first needs the host, starts the helper there, and ends
it after **Stop when idle** (default 600 seconds) or when Fugue quits. The helper listens only on a private socket or the
host's loopback, reached through the ssh tunnel, with a new key for each session.

### What the host needs

- **Key login with no prompt.** Fugue runs ssh in batch mode, so it cannot type a password or a passphrase. Use a
  key; if it has a passphrase, load it into ssh-agent (`ssh-add`). Connect once by hand (`ssh <host>`) to accept
  its host key. Your ssh config's user, port, key and ProxyJump are used as they are.
- **Port forwarding allowed** by its sshd (`AllowTcpForwarding yes`, the default).
- **The helper** in `~/.local/lib/fugue/` (`fugue-helper-cuda`, `-vulkan` or `-cpu`, the first found), or at the
  **Helper path** you set.
- **Models** in `~/ComfyUI/models`, `~/fugue-models` or `~/.local/share/omarchy/agent-local/models`, or the
  **Model folders** you set.
- **A fetch cache** (**Fetch cache** under Advanced) if you want **Download and run** to put models there.

### Install the helper on the host

By hand, from the release of your Fugue (the tag, such as `v0.1.0-test8`; `fugue --version` says which). On the
host:

```sh
tag=v0.1.0-test8                                     # your Fugue's release
asset=fugue-helper-cuda-x86_64-linux.tar.zst         # or -vulkan-x86_64, -cpu-x86_64, cuda-aarch64 for a DGX Spark
curl -fLO "https://github.com/bmaltais/fugue/releases/download/$tag/$asset"
curl -fLO "https://github.com/bmaltais/fugue/releases/download/$tag/SHA256SUMS"
sha256sum -c --ignore-missing SHA256SUMS
mkdir -p ~/.local/lib/fugue
tar --zstd --strip-components=1 -xf "$asset" -C ~/.local/lib/fugue
```

The x86_64 tarballs need glibc 2.35 or newer; the CUDA one needs NVIDIA driver 525 or newer (570 for RTX 50
cards). The aarch64 one uses the host's own CUDA libraries. What each holds is in [docs/helper.md](../helper.md).
A helper from another release works too, one node at a time, with a warning.

`fugue pair --ssh <host>` does the install and adds the host in one command, but today only when Fugue runs from a
source checkout: it builds the CUDA helper on the host (an NVIDIA GPU, the CUDA toolkit, cmake and bash there; an
hour or more the first time). With a packaged Fugue, `--from-release` refuses, because current releases do not yet
carry the helper checksums it checks against. Signed helper downloads, so that one command works from any install,
are coming.

```sh
fugue pair --ssh gpu-box --cache ~/fugue-cache       # install, add the host, and print what Test prints
fugue pair --ssh gpu-box --upgrade                   # install this Fugue's helper again, keep the settings
fugue pair --ssh gpu-box --remove [--uninstall]      # remove the entry here (and the helper there)
```

### Add it

1. **Settings > Providers > Add a service**, then **Add** on **SSH host** (under Your own machines).
2. **Destination:** the host as your ssh config names it, such as `gpu-box` or `user@host`.
3. Optional: **Jump host** (as ssh's `-J` takes it) and **Model folders** (on the host, separated by colons).
   Under **Advanced**: **Helper path**, **Fetch cache**, **Cache limit (GB)** and **Stop when idle (seconds)**.
4. Press **Test**. It connects, starts the helper and shows one line, such as "Connected: NVIDIA GB10, helper 0.1.0,
   engine 51cb935 (matches this Fugue)", or what went wrong and what to do.

If the host also runs Fugue's helper as a service, Test warns that the two helpers share its GPU memory.

## Paired helpers

A paired helper runs all the time on a machine on your tailnet, as a systemd user service, so there is no session
to start. `fugue pair <host>` sets it up over ssh: it reads the host, prints every command it will run there and
asks once, then installs the helper in `~/.local/lib/fugue`, makes a key in `~/.config/fugue/helper.key`, writes
and starts `fugue-helper.service` bound to the host's tailnet address, and adds the host to your providers. It
never uses sudo.

- The host needs an NVIDIA GPU, Tailscale, systemd's user services and key login over ssh. The helper speaks plain
  http inside the tailnet. `--listen <address>` binds another address; one outside the tailnet needs a second yes,
  because the key and the pictures would cross that network in clear.
- `--models <dir>[:<dir>...]` names the model folders; otherwise it offers the ones it finds.
- Run it again to upgrade; the key, port and folders are kept. A failed upgrade puts the previous helper back.
- `fugue pair <host> --remove [--forget-key]` stops and removes the service and the helper, and the entry here.
- The same source-checkout limit as `fugue pair --ssh` applies today (above).
- The helper downloads models on run only when its service runs with `--cache <dir>`. `fugue pair` does not add
  it: edit `~/.config/systemd/user/fugue-helper.service` on the host (a later `fugue pair` keeps it).

## Consent and privacy

Fugue is local-first: your pictures, masks, audio, video and prompts leave this computer only when you say so.

- **Nothing is asked** for this computer, or for your own machines at private or tailnet addresses: a paired
  helper, an Omarchy host, or an SSH host whose name ssh resolves to such an address.
- **Asked once per service:** RunPod (always, pod up or not), every cloud service, and an SSH host whose address is
  public or that is reached through a jump host. Before the first run that would send anything there, Fugue shows
  "This run sends data to a service off this machine", one line per service and what it gets, with **No, cancel the
  run** and **Yes, send it**. It opens on No, so a stray Enter sends nothing.
- The yes is remembered per project. Changing the service's address or type asks again; for RunPod, so does
  changing the cloud, the first GPU or the image.
- What leaves is the inputs of the nodes placed there. Models are downloaded by the machine itself, from Hugging
  Face. Keys stay in `~/.config/fugue` (mode 0600) and are never written into a workflow or an export.
- On RunPod, TLS ends at RunPod's proxy and Cloudflare. Community hosts are third parties.
- From the command line, `fugue run` refuses with `consent_needed` until you have said yes in the window, or you
  pass `--allow-remote <service>` for that one run.

## Troubleshooting

**The pod's log says "RunPod refused the key Fugue has for reading this pod's log (HTTP 403: the key lacks
pods:read)".** The key can start pods but not read them. Make a key with read access at RunPod and paste it in
**Settings > Providers > RunPod > Key**. Fugue checks a new key against the running pod before it keeps it.

**A run warns "linked_jobs_off: …its stages run one at a time."** The helper on that machine is another engine
build than your Fugue. The run works, one node at a time. On RunPod it means the pod's image is older than your
Fugue: start a new pod. On an SSH host, install the helper of your Fugue's release (above), or run `fugue pair
--ssh <host> --upgrade`; on a paired helper, run `fugue pair <host>` again.

**"…the pod's helper is too old to send them in parts".** The job's files are over 70 MB and the pod's image
predates uploads in parts. Start the pod again from a newer image, or use a machine of your own.

**"the host key of <host> is not known yet".** Run `ssh <host>` once in a terminal, check the fingerprint and
accept it. If it says the host key has changed, Fugue will not connect: check that it is the right machine, then
`ssh-keygen -R <host>`.

**"ssh could not log in to <host> without asking you for something".** Load your key into ssh-agent (`ssh-add`).

**"there is no Fugue helper on <host> at that path".** Install it (above), or set **Helper path**.

**"<host> would not let ssh forward the port Fugue needs".** Its sshd needs `AllowTcpForwarding yes`.

**A GPU is out of stock.** The GPU picker shows each GPU's availability, and the data center picker the stock of
your GPUs in each data center. "None of your GPUs has stock in <data center> now: a start would be refused" means
choose another data center or other GPUs. A start tries your GPUs in your order; with a data center set, those in
stock there go first. A network volume
ties the pod to its data center, so while that data center has none of your GPUs, a start there fails: wait, or
choose other GPUs.

**"Start the RunPod pod first".** Press **Start** in **Settings > Providers > RunPod**, or run `fugue runpod
start`.

**"<host> is not answering, and this workflow runs on it".** Check that the machine is on and that `ssh <host>`
works, or choose **This computer** in **Where this workflow runs**.

**A model will not download on the host.** The helper sends no credentials, so a gated Hugging Face model cannot be
fetched there: put the file in the host's model folder by hand.

**"An earlier start was not finished".** A start was cut off and a pod it made may still be billing. Press **Clean
up** to end every pod of that start.
