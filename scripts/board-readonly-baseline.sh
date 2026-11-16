#!/bin/sh
# BusyBox ash-compatible. Read-only board inventory; no service or hardware writes.
cubee_show_file()
{
    if [ -r "$1" ]; then
        printf '\nFILE %s\n' "$1"
        cat "$1"
    fi
}

if ! command -v cat >/dev/null 2>&1; then
    printf 'Required command missing: cat\n' >&2
    exit 1
fi

printf 'CUBEE_BOARD_BASELINE_BEGIN\n'
if command -v uname >/dev/null 2>&1; then
    uname -a
fi
if command -v date >/dev/null 2>&1; then
    date -u
    date +%s
fi
for cubee_path in /proc/version /proc/cmdline /proc/mtd /proc/meminfo \
    /proc/umap/media-mem /proc/sys/kernel/random/boot_id; do
    cubee_show_file "$cubee_path"
done
if command -v ifconfig >/dev/null 2>&1; then
    ifconfig
elif command -v ip >/dev/null 2>&1; then
    ip address show
fi
for cubee_ca in /etc/ssl/certs/ca-certificates.crt /etc/ssl/cert.pem; do
    if [ -r "$cubee_ca" ]; then
        printf 'CA_FILE_PRESENT %s\n' "$cubee_ca"
    fi
done
for cubee_tool in sha256sum openssl curl wget scp sftp; do
    if command -v "$cubee_tool" >/dev/null 2>&1; then
        printf 'COMMAND_PRESENT %s\n' "$cubee_tool"
    fi
done
printf 'CUBEE_BOARD_BASELINE_END\n'
