# Agent rules for grpc-pdfium

One of three interchangeable PDF backend services (grpc-pdfium, grpc-qparse,
grpc-poppler) implementing `PdfBackendService`, package
`ai.protomolt.parse.pdf.v1`. gRParse is the client (single target or a comma
list for consensus mode via `GRPARSE_PDF_BACKEND`).

- **The contract lives in the parser-protos repo**
  (`git.rokkon.com/ai-pipestream/parser-protos`, GitHub mirror of the same
  name). This build downloads the proto files from it at the commit pinned
  in `CMakeLists.txt` (`PDF_PROTOS_COMMIT`, per-file sha256). gRParse
  `backends/` carries identical copies. To change the contract: land the
  same bytes in parser-protos and gRParse `backends/`, then advance the pin
  and hashes here. The contract is additive only; never renumber, retype,
  or remove anything.
- **This project is NOT part of the pipestream-ai platform.** Never put the
  contract in, or take dependencies from, `/work/main/pipestream-ai` or the
  `pipestream-protos` repo. (The contract briefly lived there as a
  `pdf-backend` module; reverted 2026-09-04. Do not repeat that.)
- Word-level text cells come from PDFium LOOSE char boxes; that granularity
  is load-bearing for gRParse's fold. Do not switch to tight-ink or
  line-level cells without running both the differential harness and a
  gRParse scorecard leg.
- Page geometry is crop-relative (`PageInfo.page_space =
  PAGE_SPACE_CROP_BOX`): every family is extracted in PDFium's user space
  and shifted by the CropBox origin in one place, `src/page_space.*`, after
  extraction. A new geometry field must be added there, or it ships in the
  wrong frame.
- The content-addressed handshake (`PdfDocument.sha256`, cache verdicts
  `LOAD_STATUS_BYTES_REQUIRED` / `LOAD_STATUS_HASH_MISMATCH`) lives in the
  FRONT process only (`src/proxy_service_impl.cpp`, `src/byte_cache.*`):
  it owns the client-facing wire, and workers always receive full bytes
  over their unix sockets. A worker's only state is derived: the page
  inventory cache in `src/pdfium_engine.cpp`, keyed by the hash the front
  forwards (it relies on the front's hash check), so `Parse` loads only the
  requested pages after the first call for a document. Byte cache bounds
  are env knobs `GRPC_PDFIUM_CACHE_MAX_DOCUMENTS` (default 8, 0 disables) and
  `GRPC_PDFIUM_CACHE_MAX_BYTES` (default 2 GiB). SHA-256 is boringssl's
  one-shot `SHA256()` (`src/sha256.*`), the TLS library gRPC already
  builds; do not add another crypto dependency.
- The worker pool is split by role (`src/worker_role.h`): text workers
  (`GRPC_PDFIUM_WORKERS`, default 4) serve Probe and Parse, render workers
  (`GRPC_PDFIUM_RENDER_WORKERS`, default 2) serve Render, and a worker
  refuses the other role's RPCs. Never route text work to a process that
  has rendered: rendering a page whose non-embedded TrueType font PDFium
  fits with its multiple-master substitute leaves that face changed, and
  later char boxes in the process move (right edges by up to 0.54 pt), so
  Parse output would depend on scheduling. Nothing on the Parse path may
  call `FPDF_RenderPage*` either.
- The front bounds every worker lease (`src/proxy_service_impl.cpp`,
  `src/worker_pool.*`): worker calls are made with
  `ClientContext::FromServerContext`, so the client's deadline and
  cancellation reach them; an abandoned call kills its worker; the wait for
  a free worker ends at `GRPC_PDFIUM_QUEUE_TIMEOUT_S` (RESOURCE_EXHAUSTED);
  and the pool watchdog kills a worker whose call forwards nothing for
  `GRPC_PDFIUM_REQUEST_TIMEOUT_S` (DEADLINE_EXCEEDED; CANCELLED when the
  front was stuck writing to a client that stopped reading). Both default to
  300 s, 0 turns one off, and a value that is not whole seconds up to a
  week stops the start. Respawns run outside the pool lock. Work that
  forwards nothing (the first-Parse page inventory) counts as progress
  through `PdfiumEngine::SetProgressHook`: the worker sends one datagram per
  quarter second at most on its `--progress-fd` socket pair end, and the
  watchdog drains the front's end each tick. New long phases that stream
  nothing must call the hook too.
- Every byte string copied from the document into a proto `string` field
  (`ByteField` results: URIs, signature `/SubFilter` and `/M`, font names)
  goes through `ValidUtf8` (`src/utf8.*`); protobuf rejects invalid UTF-8
  and the client loses the whole stream. `Utf16Field` output is already
  valid.
  Each worker caps its own address space at
  `GRPC_PDFIUM_WORKER_MAX_BYTES` (default 3 GiB, 0 off) and disables core
  dumps (`src/main.cpp`): PDFium decodes whole streams with no size check
  of its own, so that limit, not the engine's payload ceilings, is what
  bounds a decompression bomb. Workers run on one malloc arena
  (`M_ARENA_MAX` 1, set before any thread starts): glibc's per-thread
  arenas reserve 64 MiB of address space each, and on a many-core host an
  idle worker's gRPC threads reserved over 1 GiB of the limit that way.
- The front and every worker hand unused heap memory back once their work is
  done (`src/idle_trim.*`): a thread looks at the process's processor time
  once a second and calls `malloc_trim` after the first idle second. It
  starts after `LimitWorkerMemory`, which must run before any thread.
- The pool knows whether it can serve (`src/worker_pool.*`): a worker is up
  when its process runs and its socket answered. The front refuses to start
  (exit 1, before it binds) unless every first worker comes up. After that
  the watchdog reaps a worker that dies while idle and starts it again, and
  the gRPC health service says NOT_SERVING while a role (text or render) has
  no worker up. `Acquire` leases a worker that is up first. Do not put the
  health status back to a constant.
- `ParseStream` (bidi) is assembled in the FRONT (`src/proxy_service_impl.cpp`,
  `src/parse_stream_session.*`): the front takes the chunked upload, then
  forwards the open and every `ParsePages` to text workers and every
  `RenderPages` to render workers as ordinary Parse/Render calls carrying the
  whole bytes, up to three of one stream's requests at once, so the role split
  holds. A `Cancel` ends its worker call (the lease is abandoned like a client
  that went away). Uploads are capped at 512 MiB (the worker socket's message
  limit); a verified upload goes into the byte cache. Role workers refuse
  `ParseStream` with FAILED_PRECONDITION; only a `kAny` service (the
  in-process tests) serves it directly.
- PDFium has depth limits of its own and reports nothing when they cut:
  no content of a form XObject nested more than 40 forms deep, no
  structure element more than 32 levels below the root. `src/pdfium_tier12.cpp`
  turns both into warnings (`kPdfiumFormLevels`, `kPdfiumStructLevels`; the
  structure check compares the page's MCIDs with the ones the returned
  nodes own) and `tier12_fixture_test` pins the two numbers, so a PDFium
  upgrade that moves a limit fails the test. Do not drop anything on a
  page or in a tree without a `ParseWarning` in its family.
- Default port is 50069 (`GRPC_PDFIUM_PORT` overrides). 50051/50052/50053
  belong to gRParse, grPOIc, and grpc-libreoffice; the PDF backends own
  50069 (pdfium), 50070 (qparse), 50071 (poppler) in the workspace table.
- `GetServiceInfo` is served by both the front and the workers, answered
  from `src/service_info.h`: `backend_name`/`engine_version` are the exact
  strings `Probe` reports, `build_version` comes from the
  `GRPC_PDFIUM_BUILD_VERSION` define (CMake cache var; Docker builds pass
  the image tag, local builds fall back to `git describe`, then "dev"),
  and the `UiInfo` block follows the family convention (no web UI yet; the
  description says so).
- The Docker image is multi-stage: the build stage (Debian trixie
  toolchain) runs the ctest suite as a gate; the runtime is the hardened
  `dhi.io/debian-base:trixie-debian13` base (glibc only, no package
  manager, no ldconfig, uid 65532) carrying the binary plus the staged
  shared-library closure (`scripts/stage-runtime-libs.sh`, PDFium
  included) under `/usr/local/lib` on `LD_LIBRARY_PATH`. The build stage
  must stay on a glibc no newer than the runtime base's (2.41); a build on
  ubuntu 26.04 produces a binary the base cannot load.
  `GRPC_PDFIUM_RUNTIME_IMAGE` swaps the base. A read-only container needs
  `--tmpfs /tmp` for the worker sockets. `scripts/smoke-test.sh IMAGE` is
  the boot gate (closure, boot to listening under the hardened flags, uid,
  worker count); `ci.yml` runs the image build then the smoke test on
  push/PR, and `.github/workflows/publish.yml` builds, smoke-tests, and
  only then pushes `docker.io/pipestreamai/grpc-pdfium:latest` on push to
  `main` as a linux/amd64 + linux/arm64 manifest list (each leg pushes by
  digest and boot-proofs its own on its own architecture; the arm64 leg
  runs natively on GitHub's hosted `ubuntu-24.04-arm` runner); Docker Hub auth via the `DOCKER_USER`/`DOCKER_TOKEN`
  org secrets.

## Pull requests, reviews and merges

- A draft is work in progress. No CI builds it, because every build here compiles gRPC first.
- Every pull request shows its receipts: the tests its author wrote for it, and
  the run in which they passed. A reviewer's `PASS` means that the reviewer
  checked that those tests really exercise the function and its edge cases.
- A pull request with green checks, two real reviews and no open finding goes
  straight into main, and main is merged into `develop` afterwards. It gets the
  whole CI. It needs no new run when its last one is recent and main has hardly
  changed since.
- `develop`, which is based on main, is for changes that need testing together.
- A pull request that is ready is merged into one of the two. Whoever merges it
  closes its issues, with what proves them done. What is found on the way is
  fixed in the same pull request, not put into a follow-up issue.
- The long CI does not run on the way into `develop`. `scripts/ci-plan.sh` lists what runs
  when. Run the tests on your own machine before you call a pull request ready.
- The merged version on `develop` gets two to three review passes, by how
  complex it is, from different reviewers who did not write it. They are posted
  on the pull request from `develop` to main. It is merged with two `PASS`
  verdicts at its head, no unresolved `BLOCK`, and green checks. If main has
  something that `develop` lacks, it is merged into `develop` first. Afterwards
  `develop` is brought up to main.
- Dependency bumps keep the rule that gRParse's `AGENTS.md` gives for them.
- A pull request that breaks `develop` is reverted there, and the rest goes on
  without it.
- Nothing is pushed to main. An urgent fix is a pull request like any other.
- A reviewer may fix a draft, and says so in a comment on it before starting.
- A `BLOCK` means a problem in the code, and the reviewer names it: the file
  and the behaviour that is wrong. CI that has not finished, a reviewer
  standing aside or recusing, and a conflict are not a `BLOCK`.
- A new commit alone does not resolve a `BLOCK`. Its reviewer withdraws it
  with a later `PASS`, or a reviewer of the new head says in the `PASS` that
  the finding is fixed.
- No test is removed or weakened to make any of this pass.
- No script checks these rules in this repository yet. They come before any
  other line in it about pushing to `main` or merging it, here or on Forgejo.
