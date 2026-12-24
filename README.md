# grpc-pdfium

A gRPC PDF backend service around PDFium, implementing the fleet's common
`PdfBackendService` contract (`ai.protomolt.parse.pdf.v1`, from the
parser-protos commit this build pins). Apache-2.0, engine included:
this is the standard PDF backend of the parsing fleet.

Status: tiers 0-2. The engine is the sha256-pinned PDFium prebuilt
(chromium/8035, 154.0.8035.0, non-V8/non-XFA, the pypdfium2 precedent).
Served families: typed load status, page inventory, text cells with font
references, page rasters, document metadata, encryption info, fonts with
embedded programs, placed images, hyperlinks, outline, annotations, form
fields, attachments, vector shapes, the tagged structure tree, signatures,
JavaScript listing, and page thumbnails. `Probe` gives per-document
verdicts (a document without an outline declares the family absent); deep
graphics resources are declared unsupported, since this engine does not
type them out. Engine limits worth knowing: no XMP packet and no custom
info keys reach the public API, so `DocMeta` fills the standard keys only.

PDFium keeps process-global state and is not thread-safe, so the service
runs as a pool of single-threaded worker processes behind a gRPC front.
Workers speak the same contract over unix sockets, die with the front
(`PR_SET_PDEATHSIG`), and a crash on a hostile document costs one worker,
which is respawned.

The pool has two roles that never share a process. Text workers
(`GRPC_PDFIUM_WORKERS`, default 4) serve `Probe` and `Parse`; render
workers (`GRPC_PDFIUM_RENDER_WORKERS`, default 2) serve `Render`. Each
count is at least 1, and each role has its own wait for a free worker. The
split keeps text output deterministic: for a non-embedded TrueType font
with `/Widths` that PDFium has no face for, it fits a built-in
multiple-master face to the declared widths, and rendering a page left
that shared face changed, so text cells parsed later in the same process
came back with right edges moved by up to half a point. A text worker
never renders (`Parse` reads embedded thumbnails and image bitmaps, which
are decodes, not renders), so `Parse` and `Probe` answer the same for the
same bytes whichever worker serves them. Each worker is started with
`--role text` or `--role render` and refuses the other role's calls with
`FAILED_PRECONDITION`.

No request can hold a worker for good. A worker call inherits its client's
deadline and cancellation, and a call the client abandons kills its worker,
which is respawned. A request waits for a free worker no longer than its
client does, nor than `GRPC_PDFIUM_QUEUE_TIMEOUT_S` (default 300), and then
fails `RESOURCE_EXHAUSTED`. A watchdog kills a worker whose call forwards
nothing for `GRPC_PDFIUM_REQUEST_TIMEOUT_S` (default 300); that call ends
`DEADLINE_EXCEEDED`, or `CANCELLED` when the front was stuck writing to a
client that stopped reading (the watchdog cancels that call), and the slot
comes back respawned. A first `Parse` of a long document loads every page
for the header's inventory before it can forward anything; the engine
signals the watchdog for each page it loads (over a socket pair the worker
inherits as `--progress-fd`), so that phase is cut only when a single page
stops it for the limit, not when the whole inventory takes longer. 0 turns
either limit off; each takes whole seconds up to 604800 (a week), and any
other value stops the service at startup.

Raw byte strings the engine copies out of the document (link and outline
URIs, a signature's `/SubFilter` and `/M`, font names) go into proto
`string` fields as valid UTF-8: well-formed UTF-8 passes through, and each
byte of an ill-formed sequence is read as Latin-1 (`src/utf8.*`).

Text the cells cannot carry is counted in `ParseTrailer.warnings`, one
`PDF_FAMILY_TEXT_CELLS` warning per page and kind: glyphs PDFium could not
map to Unicode (no ToUnicode entry, no glyph name) that read as a control
code and split the word, characters whose cell text is only their raw
character code, and words with no character box. PDFium's own line-break
hyphen stays U+FFFE inside its cell; a glyph a font draws at character
code 2 is not taken for one.

A text cell set upright along the page's x axis also says where it is on
its printed line (`src/word_measures.*`); text that is at an angle, slanted
or upside down, or in a vertical writing mode, does not. `TextCell.line`
numbers the page's lines in content order: a word continues the line of the word
before it when the two meet on one baseline and the space between them is
at most four advances of the wider facing character (`src/text_lines.*`),
so the dots of a leader and a label a column away are lines of their own.
`baseline` is where the word sits, `ascent` and `descent` are what the
font says it reaches above and below it, at the size the word is drawn,
and `cap_height` is how high its flat capitals rise. PDFium
has no call for a font's capital height, so it is measured from the
outlines of the flat-topped capitals, as the height most of them rise to
(`src/font_measures.*`); a font that draws none, or whose capitals agree on
none, carries no `cap_height`, and the `.notdef` glyph PDFium draws
for a letter a subset lacks is not taken for a capital.
Nor does a font drawn in one of PDFium's multiple-master stand-in
faces (a font the file does not embed and PDFium does not know by name)
carry one: the process shares that face across documents and reading an
outline sets its weight, so a Parse would return other boxes after it
than before. For a standard font that is not embedded, the reach is that
of the face PDFium draws it with, not the published metrics of the named
font.

What the other families leave out is said the same way, in the family and
on the page it is about:

- an image or a page thumbnail whose samples PDFium cannot decode (the
  image stays listed with no `image`, and no thumbnail is sent or counted);
- an attachment whose bytes were asked for and whose file specification
  holds no embedded stream, one whose bytes PDFium reported and could not
  read, and an entry of the embedded files tree PDFium cannot open (an
  empty embedded file is `size_bytes` 0 and no warning);
- outline items below level 65, the deepest the walk follows;
- form XObjects nested more than 40 forms deep: PDFium reads no content
  there, so text, images, shapes and fonts drawn below that are missing,
  and each of those families that was asked for gets the warning;
- marked content of a tagged page that no returned structure element owns:
  PDFium leaves out structure nested more than 32 levels below the root
  without a word, and a damaged parent tree loses elements the same way;
- annotations with no `/Subtype`, and `/Annots` entries PDFium cannot open.

An annotation's `subtype_raw` is the document's own `/Subtype` name, also
for a subtype PDFium has no number for (its `kind` is then unspecified).

Each worker also runs under an address-space limit,
`GRPC_PDFIUM_WORKER_MAX_BYTES` (bytes; default 3 GiB, 0 turns it off,
otherwise at least 256 MiB), with core dumps off. PDFium decodes a stream
in full, up to 1 GiB, even to report an attachment's size, so a document of
a few kilobytes of nested Flate can ask for gigabytes. That decode happens
only when a Parse sets `include_attachment_data` (so `size_bytes` is left
unset otherwise); under the limit the allocation fails, the worker dies,
that call ends `UNAVAILABLE`, and the slot is respawned. The default leaves room for a 520 MiB document and a
512 MiB raster; lower it when documents and rasters are smaller.

The image sets `MALLOC_ARENA_MAX=2`, which the workers inherit. By default
glibc opens up to eight heaps per core in each process, and each heap
retains what its largest document needed: on a Jetson with 6 cores the
service peaked at 982 MB with the default and 496 MB with this limit, at the
same speed. Set it when you run the binary outside the image.

A process whose work is done hands its unused heap memory back: after a
second that used almost no processor time, the front and each worker trim
their heap once (`src/idle_trim.h`). A process that stays busy is left
alone. An idle one trims again whenever its timers have added up to 10 ms of
work; such a trim takes a fraction of a millisecond. Without the trim a worker
keeps what its largest document needed.

The content-addressed handshake (`PdfDocument.sha256`) is served by the
front process, which owns the client-facing wire: it verifies a supplied
hash against the bytes (a mismatch answers `LOAD_STATUS_HASH_MISMATCH`),
caches verified bytes, and answers hash-only lookups from the cache (a miss
answers `LOAD_STATUS_BYTES_REQUIRED`). Both verdicts are typed on each
RPC's own surface: `ProbeResponse.capabilities`, the `Parse` header, the
`RenderResponse` head. Workers always receive full bytes over their unix
sockets and keep no document bytes, so a worker respawn never loses cached
content. The cache is an in-memory LRU bounded by document count
(`GRPC_PDFIUM_CACHE_MAX_DOCUMENTS`, default 8; 0 disables) and by total
bytes (`GRPC_PDFIUM_CACHE_MAX_BYTES`, default 2 GiB). Hashes come from the
boringssl the gRPC build already carries.

`Parse` loads only the pages its range selects, one at a time. Its header
still lists every page, and PDFium reads page boxes and rotation only from
a loaded page, so each worker remembers the page inventory of the last few
documents it parsed, keyed by the same hash; a client that parses one page
per call pays a load of every page once per document, not once per call.

Page geometry follows the contract frame: PDF user space before `/Rotate`,
shifted so the CropBox's bottom-left corner is (0, 0). That holds for text
cells and their quads, images, vector shapes, links, annotations, form
widgets, and link and outline destinations (which use the frame of the page
they target). Every `PageInfo` says so with `page_space =
PAGE_SPACE_CROP_BOX`; its `media_box` and `crop_box` stay as stored. PDFium
reports user space, so the engine shifts each finished page chunk once
(`src/page_space.*`).

## Build and test

```bash
cmake -S . -B build
cmake --build build -j
ctest --test-dir build --output-on-failure
```

The contract protos come from the pinned parser-protos commit
(sha256-verified download at configure time). To develop against a local
contract instead, point at a directory holding the two proto files:

```bash
cmake -S . -B build -DPDF_PROTO_LOCAL_DIR=/path/to/gRParse/backends
```

## Run

```bash
./build/grpc_pdfium           # listens on 0.0.0.0:50069 (fleet default)
GRPC_PDFIUM_PORT=50100 ./build/grpc_pdfium   # env override
```

Health and server reflection are enabled. The health service follows the
worker pool: it answers `NOT_SERVING` while the text role or the render role
has no worker up, and the front exits at startup, before it binds, when a
worker cannot be started. `Probe`, `Parse`, `Render`, and
`GetServiceInfo` are the service surface. `GetServiceInfo` reports the
backend identity (`backend_name` and `engine_version` are the same strings
`Probe` reports), the build version (the image tag in Docker builds, a
`git describe` fallback locally), and the family `UiInfo` block for the
demo shell (no web UI yet; the description says so).

## Docker

```bash
docker build -t grpc-pdfium .
docker run --rm --read-only --tmpfs /tmp -p 50069:50069 grpc-pdfium
scripts/smoke-test.sh grpc-pdfium     # boot-proof a built image
```

The build stage (a Debian trixie toolchain) runs the test suite and the
tests gate the image. The runtime stage is the hardened
`dhi.io/debian-base:trixie-debian13` base: glibc and nothing else, no
package manager, no ldconfig, and the service runs as uid 65532 out of the
box, so no `--user` flag is needed. It carries the one executable (front and
worker in a single binary) plus the shared libraries it needs beyond glibc
(the PDFium engine, libstdc++, libgcc_s), staged from the build stage into
`/usr/local/lib` and found through `LD_LIBRARY_PATH`;
`scripts/stage-runtime-libs.sh` copies that closure at build time and
fails the build if anything would resolve from outside it. The base is
swappable with `--build-arg GRPC_PDFIUM_RUNTIME_IMAGE=<image>` for any
image whose glibc is 2.41 or newer.

The container runs read-only with one requirement: the front spawns its
workers itself and needs a writable `/tmp` for their unix sockets, so
`--read-only` must come with `--tmpfs /tmp` (a compose service needs a
`tmpfs: [/tmp]` entry beside `read_only: true`). Without it the front exits
at startup with "failed to create the worker socket directory".

`scripts/smoke-test.sh IMAGE` is the boot gate CI and the publish workflow
run before any push: the library closure resolves inside the image (the
dynamic loader reports it, since the base has no `ldd`), the front reaches
its "listening on" line under `--read-only --tmpfs /tmp --cap-drop ALL`,
every process runs as uid 65532, and the worker pool is spawned in full.
Pushes to `main` republish `docker.io/pipestreamai/grpc-pdfium:latest`
as a linux/amd64 + linux/arm64 manifest list (the arm64 leg builds
natively on GitHub's hosted arm64 runner; each leg boot-proofs its own
pushed digest before the tag is assembled); a manual `workflow_dispatch`
with a version input also tags that version and stamps it as the build
version.
