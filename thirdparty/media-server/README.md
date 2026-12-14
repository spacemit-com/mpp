# media-server board library

MPP links the RISC-V64 shared library from this directory. The upstream source
is maintained in the internal media-server GitLab repository. This MPP tree
stores the board library and the matching headers needed to compile the MPP
adapters. Building MPP does not require a separate media-server development
package.

## Binary provenance

- Debian package: `libmedia-server1 1.0.0-1`, architecture `riscv64`
- Development headers: `libmedia-server-dev 1.0.0-1`, architecture `riscv64`
- Upstream repository: `ireader/media-server`
- Upstream source commit: `404cab74825388fa7e6c473102fb74d3bc7cbf76`
- Internal media-server packaging commit: `fe40e23603355292ef5fe8582543a6dc0cadb4d0`
- Shared library SONAME: `libmedia-server.so.1`
- `libmedia-server.so.1.0.0` SHA-256: `870f7143c2f791a463b778a1669b7f011d60db2a6f3c15cdf19417467af85078`

The `.so` and headers were copied from the RISC-V64 Debian packages above.
MPP's Debian package bundles the `.so`, so installing MPP does not require a
separate media-server Debian package.
The library depends on the board's glibc, `libm`, and RISC-V LP64D ABI. Its
Debian package declares `libc6 (>= 2.38)`.

`CMakeLists.txt` exposes `MediaServer::media-server` as an imported shared
library. The existing internal `ms_*` CMake targets remain as interface aliases
so MPP modules and tests continue linking against the same single `.so`.
MPP installs the shared library in `/usr/lib/spacemit-mpp`; `libspacemit_mpp.so` uses an `$ORIGIN` RPATH to find it.

The upstream license files for the library and its bundled ireader dependencies
are kept in this directory. Debian package copyright metadata is recorded in
[debian/copyright](../../debian/copyright).
