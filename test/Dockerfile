# For make check with both kinds of shim:
# (seccomp: or the checks of states in a new process are left out)
#   podman build -t p8n-test test && podman run --rm --security-opt seccomp=unconfined -v "$PWD:/w" -w /w p8n-test make check B=/tmp/b
FROM docker.io/library/debian:trixie
RUN dpkg --add-architecture i386 && apt-get update -qq && DEBIAN_FRONTEND=noninteractive apt-get install -y -qq \
	--no-install-recommends make gcc-multilib libsdl2-dev libsdl2-2.0-0:i386 >/dev/null \
	&& ln -s libSDL2-2.0.so.0 /usr/lib/i386-linux-gnu/libSDL2.so \
	&& mkdir -p /usr/include/i386-linux-gnu && ln -s ../x86_64-linux-gnu/SDL2 /usr/include/i386-linux-gnu/SDL2
