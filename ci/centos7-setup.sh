#!/bin/bash
# CentOS 7: GCC 4.8.5 (system compiler) and Clang 3.4.2 (EPEL 7), from archives.
set -e
rm -f /etc/yum.repos.d/*.repo
cat > /etc/yum.repos.d/archive.repo <<'R'
[base]
name=CentOS 7.9 base (archive)
baseurl=https://archive.kernel.org/centos-vault/7.9.2009/os/x86_64/
gpgcheck=0
[updates]
name=CentOS 7.9 updates (archive)
baseurl=https://archive.kernel.org/centos-vault/7.9.2009/updates/x86_64/
gpgcheck=0
[epel]
name=EPEL 7 (archive)
baseurl=https://archives.fedoraproject.org/pub/archive/epel/7/x86_64/
gpgcheck=0
R
for i in 1 2 3; do yum -q -y install gcc-c++ make clang >/dev/null 2>&1 && break; sleep 10; done
command -v make >/dev/null && command -v clang++ >/dev/null || { echo "yum install failed" >&2; exit 1; }
g++ --version | head -1
clang++ --version | head -1
