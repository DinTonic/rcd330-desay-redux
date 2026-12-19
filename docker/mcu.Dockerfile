# The radio MCU tools (tools/radio-bin, docs/radio-mcu.md): Python with Unicorn and Capstone for the emulator gates,
# and clang (with its ARM target) for ext_build.py --rebuild. The default build links the prebuilt objects and needs
# no compiler. Native platform: the emulator runs much faster without QEMU under it.
FROM debian:bookworm-slim
RUN apt-get update -qq && DEBIAN_FRONTEND=noninteractive apt-get install -y -qq --no-install-recommends \
 python3 python3-venv clang >/dev/null && rm -rf /var/lib/apt/lists/*
RUN python3 -m venv /opt/mcu && /opt/mcu/bin/pip install -q --no-cache-dir unicorn==2.1.4 capstone==5.0.9
ENV PATH=/opt/mcu/bin:$PATH
