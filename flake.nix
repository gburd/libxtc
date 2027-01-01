{
  description = "xtc -- high-performance async/concurrency runtime for C";

  inputs = {
    nixpkgs.url      = "github:NixOS/nixpkgs/nixos-24.11";
    flake-utils.url  = "github:numtide/flake-utils";
    # uringscope: eBPF tracer/analyzer for io_uring (per-op latency, io-wq
    # punts, SQEs per enter, CQ overflow, leaks, buffer hazards).  Used by
    # scripts/uring-gate.sh during development and as a release gate; see
    # AGENTS.md "io_uring use is a release gate".  Linux only.
    uringscope = {
      url = "github:rch0wdhury/uringscope/v0.3.0";
      inputs.nixpkgs.follows = "nixpkgs";
    };
  };

  outputs = { self, nixpkgs, flake-utils, uringscope }:
    flake-utils.lib.eachDefaultSystem (system:
      let
        pkgs = import nixpkgs { inherit system; };

        # The release name (dist/release_name.sh): a development release's
        # CalVer name from dist/release.in, else the ABI level.
        version = pkgs.lib.removeSuffix "\n" (builtins.readFile
          (if builtins.pathExists ./dist/release.in
           then ./dist/release.in else ./dist/version.in));

        # ------------------------------------------------------------------
        #  libhegel -- property-based testing engine (C ABI)
        # ------------------------------------------------------------------
        # hegeldev/hegel-rust's libhegel is the official C-ABI binding to
        # Hegel's native engine.  It runs ENTIRELY IN-PROCESS: generation,
        # shrinking and the example database all live inside the shared
        # library, so there is no server process and nothing to put on PATH.
        #
        # This replaces gburd/hegel-c, which libxtc's PBT tier targeted
        # until 2026-09.  That project is deprecated/read-only and its
        # socket protocol was removed upstream: the client and the server
        # never actually spoke, so every property SKIPPED at runtime for the
        # tier's entire life while the README counted them as coverage.
        #
        # Prebuilt release artifacts rather than a source build: upstream's
        # own flake builds via rustPlatform.buildRustPackage, which fetches
        # ~140 crates at build time -- exactly the dependency that makes an
        # offline or restricted-network `nix develop` fail.  The published
        # libhegel-<os>-<arch> assets are one pinned hash each.  The
        # tradeoff is per-platform coverage: platforms upstream does not
        # publish for degrade to "no hegel", which configure already handles
        # with a loud SKIP.
        hegelVersion = "0.36.5";
        hegelBase =
          "https://github.com/hegeldev/hegel-rust/releases/download/v${hegelVersion}";

        hegelArtifacts = {
          "x86_64-linux" = {
            file = "libhegel-linux-amd64.so";
            hash = "sha256-MJzKFaazWIibe6ytz7rf9MzTLElm58/KZkXAsBb8j5I=";
          };
          "aarch64-linux" = {
            file = "libhegel-linux-arm64.so";
            hash = "sha256-U0VfJDNb7Y63H55CWHq6i/rOnPwudK1gswItglU0Lt0=";
          };
          "aarch64-darwin" = {
            file = "libhegel-darwin-arm64.dylib";
            hash = "sha256-9YHZTATM/nm6NRhvSIhHzYUqFOhWrrZ0lSx/UkRsicY=";
          };
        };

        hegelArtifact = hegelArtifacts.${system} or null;

        libhegel =
          if hegelArtifact == null then null else
          pkgs.stdenv.mkDerivation {
            pname = "libhegel";
            version = hegelVersion;
            dontUnpack = true;

            nativeBuildInputs =
              pkgs.lib.optionals pkgs.stdenv.isLinux [ pkgs.patchelf ];

            header = pkgs.fetchurl {
              url = "${hegelBase}/hegel.h";
              hash = "sha256-iJbxepWn+55g0/8ASFROyEW+KqbtZUGreRwhnH585/k=";
            };
            lib = pkgs.fetchurl {
              url = "${hegelBase}/${hegelArtifact.file}";
              inherit (hegelArtifact) hash;
            };

            soname =
              "libhegel${pkgs.stdenv.hostPlatform.extensions.sharedLibrary}";

            installPhase = ''
              mkdir -p "$out/lib/pkgconfig" "$out/include"
              cp "$header" "$out/include/hegel.h"
              install -m755 "$lib" "$out/lib/$soname"
            ''
            # The released .so carries no SONAME and no RPATH, so on NixOS
            # it would not find libgcc_s / libc at load time.
            + pkgs.lib.optionalString pkgs.stdenv.isLinux ''
              patchelf --set-soname "$soname" \
                --set-rpath "${pkgs.stdenv.cc.cc.lib}/lib" "$out/lib/$soname"
            '' + pkgs.lib.optionalString pkgs.stdenv.isDarwin ''
              install_name_tool -id "$out/lib/$soname" "$out/lib/$soname"
            '' + ''
              chmod 555 "$out/lib/$soname"
              cat > "$out/lib/pkgconfig/hegel.pc" <<EOF
              prefix=$out
              exec_prefix=$out
              libdir=$out/lib
              includedir=$out/include

              Name: hegel
              Description: libhegel -- Hegel's native PBT engine (C ABI)
              Version: ${hegelVersion}
              Libs: -L$out/lib -lhegel -Wl,-rpath,$out/lib
              Cflags: -I$out/include
              EOF
            '';
          };

        # The actual library build.  xtc mandates an out-of-source build
        # driven from dist/configure; we create a build dir, configure
        # with --enable-shared, build, run the test suite, and install
        # into $out.  liburing is Linux-only.
        xtc = pkgs.stdenv.mkDerivation {
          pname = "xtc";
          inherit version;
          src = self;

          nativeBuildInputs = with pkgs; [ autoconf gcc gnumake pkg-config ];
          buildInputs = with pkgs; [ openssl ]
            ++ pkgs.lib.optional pkgs.stdenv.isLinux liburing
            # DPDK: optional userspace-networking backend, Linux-only.
            # Present so `configure --with-dpdk` can find libdpdk via
            # pkg-config; the default build does not require it.
            ++ pkgs.lib.optional pkgs.stdenv.isLinux dpdk;

          # configure.ac forbids configuring in the source root, so we
          # run it from a dedicated build directory.
          configurePhase = ''
            runHook preConfigure
            mkdir -p build_nix
            cd build_nix
            ../dist/configure \
              --prefix=$out \
              --enable-shared \
              --with-tls=auto
            runHook postConfigure
          '';

          buildPhase = ''
            runHook preBuild
            make -j$NIX_BUILD_CORES
            runHook postBuild
          '';

          doCheck = false;
          # The project's `make check` target mixes C unit tests with
          # shell meta-tests that need autoreconf, a writable source
          # tree, and host env vars (XTC_SRC_DIR) not present in the
          # Nix sandbox; run it from the devShell or CI instead.  The
          # packaging gate here is that the library builds and installs.

          installPhase = ''
            runHook preInstall
            make install
            runHook postInstall
          '';

          meta = with pkgs.lib; {
            description = "High-performance async/concurrency runtime for C";
            homepage    = "https://codeberg.org/gregburd/libxtc";
            license     = [ licenses.isc licenses.postgresql ];
            platforms   = platforms.unix;
          };
        };
      in {
        packages.default = xtc;
        packages.xtc     = xtc;

        devShells.default = pkgs.mkShell {
          # libhegel (property-based testing) when upstream publishes an
          # artifact for this platform; absent elsewhere, and configure's
          # --with-hegel then leaves the tier as a loud SKIP.
          packages = pkgs.lib.optional (libhegel != null) libhegel
            ++ (with pkgs; [
            # Toolchain
            gcc14 clang_18 lld
            # Build systems
            autoconf automake libtool gnumake
            meson ninja pkg-config
            # TLS backend (default --with-tls=auto picks openssl)
            openssl
            # Test / lint / doc
            shellcheck mandoc
            valgrind gdb lcov gcovr
            # Bounded model checking (make check-cbmc / test/cbmc/run.sh).
            # NOTE: nixpkgs ships CBMC 6.x, which ABORTS with "pointer
            # handling for concurrency is unsound" on every concurrent
            # harness (verified on 6.4.0/6.9.0) -- run.sh detects that and
            # SKIPs with an explanation rather than reporting 14 false
            # failures.  To actually VERIFY, install CBMC 5.x (5.95.1 is
            # the validated release) and put it ahead on PATH; the
            # per-harness bounds in run.sh were tuned against it.
            cbmc
            # Misc
            gawk
          ]
          # DPDK is Linux-only; make it available in the dev shell so
          # `configure --with-dpdk` can find it.  liburing too.
          ++ pkgs.lib.optionals pkgs.stdenv.isLinux [ liburing dpdk ]
          # io_uring tracing: uringscope (needs root or CAP_BPF+CAP_PERFMON
          # and a BTF kernel at run time) plus jq to read its JSON reports.
          ++ pkgs.lib.optionals pkgs.stdenv.isLinux [
            uringscope.packages.${system}.uringscope
            pkgs.jq
          ]
          # Attached-compute (GPU/NPU) dev resources, Linux-only.  The
          # xtc_accel base path needs none of these at build time (the
          # device probe is POSIX opendir + sysfs and the fence wait is
          # a sync_file poll), but they are present in the dev shell so
          # (a) libdrm is found for the optional --with-accel enhancement
          # path, and (b) a developer can exercise a REAL fence against
          # this box's Intel GPU (xe) + NPU (intel_vpu) via Level Zero --
          # the single most-efficient userspace that drives both.
          # libxtc itself links none of these; they are for the consumer
          # side of a local end-to-end test.
          ++ pkgs.lib.optionals pkgs.stdenv.isLinux [
            libdrm
            level-zero            # oneAPI ze: drives xe GPU + intel_vpu NPU
            intel-compute-runtime # the xe/NEO userspace ze/OpenCL driver
          ]);
          shellHook = ''
            echo "xtc dev shell ready."
            echo "  cd dist && autoreconf -i && cd .. && mkdir -p build_unix && cd build_unix && ../dist/configure && make check"
            echo "  meson setup build_meson && meson test -C build_meson"
          '';
        };
      });
}
