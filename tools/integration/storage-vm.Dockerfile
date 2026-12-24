FROM ubuntu:24.04
RUN set -e; apt-get update; \
    DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
      qemu-system-x86 busybox-static cpio e2fsprogs python3-minimal; \
    mkdir /kernel; cd /kernel; \
    apt-get download linux-image-$(apt-cache depends linux-image-virtual | sed -n 's/.*Depends: linux-image-//p' | head -1); \
    dpkg-deb -x *.deb /kernel; \
    grep -q '^CONFIG_VIRTIO_BLK=y' boot/config-*; grep -q '^CONFIG_EXT4_FS=y' boot/config-*
