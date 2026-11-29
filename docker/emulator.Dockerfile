FROM --platform=linux/arm64 ubuntu:22.04
RUN apt-get update -qq && DEBIAN_FRONTEND=noninteractive apt-get install -y -qq --no-install-recommends \
 debootstrap wget gpg ca-certificates gcc-arm-linux-gnueabihf libc6-dev-armhf-cross linux-libc-dev-armhf-cross gcc libc6-dev libegl-dev libgles-dev libegl-mesa0 libgl1-mesa-dri \
 python3 pulseaudio-utils dosfstools ffmpeg xxd e2fsprogs procps psmisc util-linux file binutils-arm-linux-gnueabihf \
 xvfb x11vnc novnc websockify weston xdotool x11-utils imagemagick x11-apps dbus libwayland-dev >/dev/null
