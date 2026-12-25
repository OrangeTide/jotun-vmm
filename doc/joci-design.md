# `joci` design

`joci` imports Docker and OCI container images into a `smolvfs` depot as version-2
`imageset` objects. Once imported, an image is a normal bundle: `jotun` boots it,
`castool` GCs and signs it, and `bundlepull` distributes it.

Usage is in `doc/sandbox-build.md` and `man/joci.1`.

## Architecture

`joci` is a separate host binary so HTTP, TLS, JSON, gzip, zstd, and tar
parsing stay out of the VMM process.

```
registry --HTTPS--> blob cache --verified--> in-memory flatten --> depot (imageset v2 + ref)
                    ~/.cache/jotun/joci
```

- **HTTP/TLS:** `libcurl` (linked into `joci` only). Redirects handled manually
  (max 5); credentials are dropped on cross-host redirects.
- **Decompression:** vendored `miniz` for gzip, `libzstd` for zstd.
- **Parsing:** small in-tree SHA-256 (`host/sha256.c`), JSON (`host/json.c`),
  and tar reader (ustar, pax, GNU long names).
- **Storage:** shared `smolvfs` CAS and `cas-imageset.c` walker.

## Pull and import flow

1. **Reference parsing:** Docker rules (`nginx` -> `docker.io/library/nginx:latest`,
   `docker.io` -> `registry-1.docker.io`; digest overrides tag).
2. **Auth:** Anonymous first. On 401, follows `Bearer` or `Basic` challenges
   using `~/.docker/config.json` (`credHelpers` -> `auths` -> `credsStore`),
   `--creds-file`, `--user`/`--password-stdin`, or a one-time `/dev/tty` prompt.
3. **Manifest resolution:** Fetches index/manifest (4 MiB cap), selects
   requested architectures (`amd64` -> `x86_64`, `arm64` -> `aarch64`; default
   host arch), rejects schema 1.
4. **Early exit:** If the target ref already holds a imageset with the same
   `upstream`, architectures, and `importer`, stops before downloading layers.
5. **Layer cache:** Downloads layers to `<cache>/blobs/sha256/<hex>` via temp
   file + digest check + rename. Existing verified blobs are reused.
6. **Flatten & commit:** Applies layers bottom-up in memory, writes blobs to
   CAS, writes `runconf 1` config blob per arch, commits `imageset 2` and moves
   the ref atomically.

The depot lock is exclusive for writers, so `joci` downloads and verifies
before opening the depot.

## Flattening rules

- **Whiteouts:** `.wh.<name>` removes `<name>` from lower layers;
  `.wh..wh..opq` clears lower-layer entries in its directory.
- **Replacement:** Directory over directory updates metadata and keeps
  children; any other combination replaces the node.
- **Symlinks:** Intermediate parent symlinks resolve inside the image root
  (40-link limit). Final symlinks, devices, fifos, and sockets use the
  `imageset-format.md` encoding.
- **Hard links:** Copy the target's hash and mode at link time.
- **Metadata:** `uid` and `gid` are recorded in the tree entry;
  `mtime` and setuid/setgid/sticky bits are zeroed
  for deterministic deduplication. Extended attributes are dropped.
- **Errors:** Empty names, NUL bytes, `..`, sparse files, and unknown tar types
  are rejected. Limits: 4 MiB manifest/config, 128 layers, 200k paths, 8 GiB
  unpacked, 1 GiB/file.

## Runtime configuration

OCI config (`Entrypoint`, `Cmd`, `Env`, `WorkingDir`, `User`) is translated
into a `runconf 1` blob referenced by a `config <variant> <hash>` row in
`imageset 2` (the variant token is the architecture). `cas_imageset_walk()`
visits both the variant root and the config hashes so GC, fsck, and
`bundlepull` preserve them.

At boot, manifest directives (`init`, `env`, `cwd`, `user`) override the image
config. Images with a `config` row never have `boot/kernel` lifted.

## Trust

- Every manifest, config, and layer is verified against its SHA-256 digest;
  each unpacked layer is verified against its `diff_id`.
- HTTPS is required (`--plain-http` only for loopback).
- A registry digest proves content matches what the registry named; for
  end-to-end provenance, sign the depot with `castool publish`.
