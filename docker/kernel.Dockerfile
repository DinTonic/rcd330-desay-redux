FROM --platform=linux/amd64 ubuntu:14.04
RUN dpkg --add-architecture i386 && apt-get update -qq && DEBIAN_FRONTEND=noninteractive apt-get install -y -qq --no-install-recommends \
 build-essential bc lzop u-boot-tools bzip2 xz-utils git-core ncurses-dev libc6:i386 libstdc++6:i386 zlib1g:i386 libncurses5:i386 \
 file python python3 ca-certificates curl e2fsprogs >/dev/null
