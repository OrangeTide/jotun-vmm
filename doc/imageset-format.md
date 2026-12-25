# The imageset guest-image manifest

An imageset is how a jotun guest image is named and distributed. It is a small
text object stored in the smolvfs content-addressed store. The object names a
root tree for each CPU architecture the image supports. The object's own hash is
the image identity: that one hash resolves to a complete, bootable, possibly
multi-arch image.

## Why a manifest object

Programs and the kernel are architecture-specific ELF files, so a multi-arch
image cannot be a single tree. Instead each architecture has its own root tree,
and the imageset object ties them together by hash. Because the store is content
addressed, arch-neutral files and whole identical subtrees are the same objects
across architectures, so they are stored and transferred once. Consequences:

- A multi-arch image costs little more than the architecture-specific binaries.
- Migrating a guest from one arch to another transfers only the objects that
  arch does not already have.
- Moving between a single-arch and a multi-arch image is cheap, because it only
  changes the imageset object, not the roots it points at.

## The object

The imageset is a typed CAS object of type `imageset`. Its payload is UTF-8
text. The host reads it with a single object read while resolving the bundle, so
the cost is one small object.

The host dispatches on what a ref or a pinned hash resolves to. If it is an
`imageset` object, the host selects the row for its own architecture and serves
that root. If it is an ordinary directory tree, the host serves it directly, so
a plain root tree still works as a bundle unchanged.

Garbage collection and fsck walk the imageset the same way the host does, so the
root trees and run configurations an imageset names are reachable and never
collected while the imageset itself is reachable.

## Format

The text is RFC 822 / deb822 style. The rules:

- The first non-blank line is the magic: `imageset <version>`. This host
  understands version `1` and version `2`.
- Every other content line is a field, written `key value`.
- A line that begins with a space or a tab is a continuation of the previous
  field's value. This lets a field such as `note` span several lines.
- A blank line is ignored.
- Unknown keys are ignored, so the format can grow without breaking old readers.

Fields:

- `variant <token> <root-tree-hash>`: one architecture variant. Repeat it once
  per architecture. At least one is required. The token is uname style, for
  example `x86_64` or `aarch64`.
- `config <token> <blob-hash>`: the run-configuration blob for a variant, which
  records the default entrypoint, environment, and working directory of an
  imported container image. Version 2 only; a writer that records no
  configuration emits version 1. A version-1 reader refuses a version-2 object
  rather than walk it incompletely.
- `name <text>`: a human-readable image name. Optional.
- `version <text>`: the image version. Optional.
- `upstream <text>`: where the image comes from. Optional.
- `note <text>`: free comment, which may fold across several lines. Optional,
  and may repeat.

### Example

```
imageset 1
name jotun-demo
version 1.0
upstream https://example.com/images/jotun-demo
note a two-arch demo image. The second and third lines of this
 note are folded continuations, indented by one space, so they
 belong to the note field rather than starting new fields.
variant x86_64  4b1467c019a378ef655544cb547ce076763e4a5a2d68069d973d53cd4e87752e
variant aarch64 5a68925fad238e29fe225eb8c116ae9fc60b972297f6bbdb20e0fef487ecf120
```

## Files in a root tree

A root tree holds regular files and directories, and also symlinks, device
nodes, fifos, and sockets. Every non-directory entry names a blob, so a special
file is stored, verified, fetched, and collected like any other; only its mode
says how to read the blob. A symlink's blob is its target text, a device node's
blob is `major:minor`, and a fifo or socket has an empty blob. These are stored
as themselves and never followed or opened while an image is built.

## Booting from an image

The host serves the selected arch root as the guest's 9P filesystem and boots
the kernel it finds at the well-known path `boot/kernel` inside that root. So
the kernel is both the bootable image and a file in the guest's own namespace.

A ref may name an imageset object, and the imageset hash may be pinned directly
(the same ref-or-hash resolution as a plain root tree), which pins an immutable
image snapshot. A kernel path given on the host command line overrides the
image, for development.

## Building an image

`jbundle` builds an image into a depot. It mirrors a staging directory per
architecture into the store, preserving nested directories so `boot/kernel`
lands where the host looks, then writes the imageset object and commits a ref to
it. Entry uid, gid, and mtime are zeroed, so the same inputs always hash the
same way and reproducible builds dedupe cleanly.

```
jbundle -d <depot> --ref root --name jotun-demo \
    --arch x86_64=staging/x86_64 \
    --arch aarch64=staging/aarch64
```

Creating a device node needs root, so `--node` adds one to the image without it
existing in the staging directory:

```
jbundle -d <depot> --ref root --arch x86_64=staging/x86_64 \
    --node dev/null,c,0666,1,3
```

The spec is `<path>,<c|b|p|s>,<octal mode>[,<major>,<minor>]`: `c` and `b` are
character and block devices and take a major and minor number, `p` is a fifo,
and `s` is a socket. The path names a directory that must already exist in every
arch tree.

`make bundle` drives this for the project's example bundle. It builds a
multi-arch image by default: the native architecture reuses the tested
`libos.elf`, and every other architecture is cross-built with clang and lld.
`BUNDLE_ARCHS` selects which architectures go in. Set it to this host's
architecture for a single-arch image that needs no cross toolchain:

```
make bundle                          # all supported arches
make bundle BUNDLE_ARCHS=x86_64      # this host's arch only
```
