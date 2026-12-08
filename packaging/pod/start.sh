#!/bin/sh
# The pod's start (Dockerfile). What Fugue relies on from RunPod's own start.sh: PUBLIC_KEY goes into root's authorized_keys, host keys
# are made on first start, sshd runs; without PUBLIC_KEY sshd stays off, as there. Then the container stays up. RunPod's env stays in
# PID 1's (tini's) environment, where Fugue's bootstrap reads it; nothing here writes it to disk.
set -eu

if [ -n "${PUBLIC_KEY:-}" ]; then
  mkdir -p /root/.ssh
  chmod 700 /root/.ssh
  printf '%s\n' "$PUBLIC_KEY" >>/root/.ssh/authorized_keys
  chmod 600 /root/.ssh/authorized_keys
  ssh-keygen -A
  mkdir -p /run/sshd
  /usr/sbin/sshd
  echo "fugue-pod: sshd started"
  for key in /etc/ssh/ssh_host_*_key.pub; do ssh-keygen -lf "$key"; done
else
  echo "fugue-pod: PUBLIC_KEY is not set; sshd was not started"
fi

exec sleep infinity
