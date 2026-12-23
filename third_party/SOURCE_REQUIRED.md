# Local dependencies for source builds

Players using the portable downloads can skip these steps.

The source snapshot excludes 29 RexLiveless images and one SDK implementation file. These files are required at build time. The full list and expected SHA-256 digests are in [SOURCE_REQUIRED.sha256](SOURCE_REQUIRED.sha256). Paths are relative to the project root.

1. Use your authorized copy of [RexLiveless at revision 444ef71ba3ee](https://github.com/masterspike52/RexLiveless/tree/444ef71ba3ee906526e7b96a5f442ceb1a7836fc). Restore only the listed images from its `assets/icons` and `assets/gamerpics` folders under `third_party/rexliveless/assets/`. The Guide's CMake build embeds these files.
2. Restore `sdk/runtime/xex/xex.cpp` from the matching [Xbox360XEXRecomp](https://github.com/TGP482/Xbox360XEXRecomp) SDK checkout. This project uses a modified SDK. Use the file digest to identify the matching version.
3. From the repository root run `sha256sum --check third_party/SOURCE_REQUIRED.sha256` with GNU coreutils. On Windows, `Get-FileHash -Algorithm SHA256` checks individual files.

Keep restored dependencies local. The source snapshot grants no permissions over third-party code, artwork or game files. See the SDK and Guide notices for attribution.
