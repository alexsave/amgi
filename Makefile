# amgi from the repository root, with make: the page is C built to WebAssembly on cdom
# (ui/Makefile, through ui/build.sh), the server is C on cbase (server/, make -C server), and starting
# it is cbase's make serve (make -C server serve), which execs the server binary itself.
#
#   make start    the submodules, the page, the server, then the server on 127.0.0.1:3000
#                 (CBASE_LISTEN=host:port, or PORT, to move it; .env.local holds GEMINI_API_KEY)
#   make dev      the same
#   make build    the page, the Anki card script (anki/Makefile) and the server (server/build/amgi), not started
#   amgi up       server/build/amgi up: the server in the background, for the command line
#                 (skills/amgi/SKILL.md); amgi down stops it
#   make dist     build/dist/amgi-macos-arm64.zip: the ready-to-run folder for an Apple Silicon Mac (tools/dist.sh)
#   make test     the C checks, then the JavaScript and Python suites (npm test: tests need node)
#   make lint     eslint (needs npm install)
#
# Node runs the tests and the linter; building and starting amgi is make and C.
.PHONY: start dev build submodules ui server anki dist test lint

start dev: build
	$(MAKE) -s -C server serve

build: ui server

submodules:
	@server/tools/submodules.sh

ui: submodules
	ui/build.sh

anki:
	$(MAKE) -s -C anki

server: submodules anki
	$(MAKE) -s -j2 -C server build/amgi build/amgi-serve

dist:
	tools/dist.sh

test:
	npm test

lint:
	npm run lint
