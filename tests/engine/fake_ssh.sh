#!/bin/sh
# A stand-in for ssh in the tests of the ssh provider (tests/engine/test_ssh_session.cpp; FUGUE_SSH names it). It changes nothing
# on the network: it links the local ends of the tunnel (each -L <socket>:...) to a socket of a test server and runs the real remote script,
# in a scratch home, as the host's /bin/sh would. Each destination `d` has a folder $FAKE_SSH_DIR/d with
#   target  the path of the test server's socket (a symlink to it is made at -L's local socket: an AF_UNIX connect follows it)
#   hostname, proxyjump, proxycommand  what `-G` says
#   fail    a line to print on stderr instead, then exit 255 (a host key, a login, a forward...)
# `-G` answers `hostname <FAKE_SSH_HOSTNAME or the file $FAKE_SSH_DIR/d/hostname>`. Every start is logged in a file of its own, one argument per line.
dir=${FAKE_SSH_DIR:?}
# One file per start (ssh.<time>.<pid>.log): two sshs started at once never interleave their lines.
{ echo "ssh"; for a in "$@"; do printf 'arg:%s\n' "$a"; done; echo "end"; } > "$dir/ssh.$(date +%s%N).$$.log"
if [ "$1" = "-G" ]; then
  for last; do :; done
  if [ -f "$dir/$last/nog" ]; then exit 255; fi
  printf 'user nobody\nhostname %s\n' "$(cat "$dir/$last/hostname" 2>/dev/null || echo "$last")"
  if [ -f "$dir/$last/proxyjump" ]; then printf 'proxyjump %s\n' "$(cat "$dir/$last/proxyjump")"; fi
  if [ -f "$dir/$last/proxycommand" ]; then printf 'proxycommand %s\n' "$(cat "$dir/$last/proxycommand")"; fi
  exit 0
fi
locals=; unixlocal=; prev=; dest=
for a in "$@"; do
  if [ "$prev" = "-L" ]; then locals="$locals ${a%%:*}"; case ${a#*:} in /*) unixlocal=${a%%:*} ;; esac; fi
  if [ "$a" = "--" ]; then dest=next; elif [ "$dest" = next ]; then dest=$a; fi
  prev=$a
done
if [ -f "$dir/$dest/fail" ]; then cat "$dir/$dest/fail" >&2; exit 255; fi
# Each -L's local end (the TCP one, and the Unix one when the session offers it) leads to the test server.
# A host whose sshd forbids Unix socket forwarding (`nounix`, or `unix-target`: another server for it, to tell the routes apart) leads the Unix end nowhere.
if [ -f "$dir/$dest/target" ]; then
  for local in $locals; do
    if [ "$local" = "$unixlocal" ] && [ -f "$dir/$dest/nounix" ]; then ln -s /nonexistent/fugue-sock "$local"
    elif [ "$local" = "$unixlocal" ] && [ -f "$dir/$dest/unix-target" ]; then ln -s "$(cat "$dir/$dest/unix-target")" "$local"
    else ln -s "$(cat "$dir/$dest/target")" "$local"; fi
  done
fi
echo "$$" >> "$dir/$dest/ssh.pids"
mkdir -p "$dir/$dest/home" "$dir/$dest/tmp" "$dir/$dest/bin"
# The host's `systemctl --user is-active fugue-helper.service`: inactive unless a test puts its own systemctl in $dir/<dest>/bin.
if [ ! -e "$dir/$dest/bin/systemctl" ]; then printf '#!/bin/sh\nexit 3\n' > "$dir/$dest/bin/systemctl"; chmod +x "$dir/$dest/bin/systemctl"; fi
PATH="$dir/$dest/bin:$PATH" HOME="$dir/$dest/home" TMPDIR="$dir/$dest/tmp" exec /bin/sh -s
