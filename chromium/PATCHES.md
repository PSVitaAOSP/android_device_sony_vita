# Chromium 138.0.7204.310 Patches for PlayStation Vita

This directory contains the reconstructed patch set and GN configuration for building
`MonochromePublic.apk` (custom Chromium 138 browser + system WebView in one APK)
for Android 8.1 (`armeabi-v7a`, Cortex-A9).

## Base Revisions

- **Chromium**: tag `138.0.7204.310` (last release supporting Android 8/9)
- **V8** (`src/v8`): `13.8.258.53` (`c16a272e`)

## 1. Vita-Specific Patches (`patches/`)

1. `patches/0001-arm-tune-mcpu.patch` — Pass `-mcpu=$arm_tune` in `cflags` and `ldflags` in `build/config/compiler/BUILD.gn` (clang ignores `-mtune` on 32-bit ARM).
2. `patches/0002-pgo-dump-browser-process.patch` — Dump the browser process LLVM `.profraw` in `NativeProfilingHandler::DumpProfilingDataOfAllProcesses` (needed for Phase 1 PGO collection only).
3. `patches/0003-disable-oom-intervention.patch` — Disable `kOomIntervention` by default in `chrome/common/chrome_features.cc` (prevents V8 context purges at 14% of 512 MB RAM).
4. `patches/0004-guard-unreachable-video-thumbnail-decoder.patch` — Guard unreachable `OnSoftwareVideoFrameDecoded` in `chrome/services/media_gallery_util/video_thumbnail_parser.cc` when both VPX and AV1 decoders are disabled (`-Werror,-Wunreachable-code`). (Verify the second `thumbnail_decoder` block in `OnEncodedVideoFrameExtracted` against base 138 on rebuild.)
5. `patches/0005-webview-single-process-and-low-ram-tuning.patch` — Force Android WebView into single-process mode (`WebViewChromiumFactoryProvider.java`) and bake in 512 MiB Vita defaults (`--enable-low-end-device-mode`, `--num-raster-threads=1`, `--gpu-rasterization-msaa-sample-count=0`, `--gpu-program-cache-size-kb=2048`, `--js-flags="--max-old-space-size=80 --max-semi-space-size=4 --concurrent-sparkplug"`, and disabling `BackForwardCache`, `SpareRendererForSitePerProcess`, `PaintHolding`) in `android_webview/lib/aw_main_delegate.cc`.
6. `patches/0006-webview-disable-helper-services-and-cap-caches.patch` — Prevent `:webview_service` and `:webview_apk` helper processes from spawning (`SafeModeController`, `DeveloperModeUtils`, `VariationsSeedLoader`, minidump/metrics/components in `AwBrowserProcess`), cap HTTP cache to 16 MiB and media cache to 8 MiB.
7. `patches/0007-chrome-single-process-and-low-ram-tuning.patch` — Bake Vita 512 MiB single-process (`--single-process`, `--no-sandbox`, `--test-type`, gated to `chrome-command-line`), spare-renderer warmup skip, low-RAM, raster, cache (`--disk-cache-size=33554432`, `--media-cache-size=8388608`, `--gpu-program-cache-size-kb=2048`), GPU memory cap (`--force-gpu-mem-available-mb=24`), V8 (`--max-old-space-size=96 --max-semi-space-size=4 --concurrent-sparkplug --concurrent-recompilation --maglev --invocation-count-for-turbofan=6000`), background/sync/watchdog-disable, and `--disable-features` (incl. `MetricsReporting`, `Ukm`, `BackgroundTracing`, `RenderDocument`, `SpeculationRulesPrefetchProxy`) flags into Java `CommandLineInitUtil` / `ChildProcessLauncherHelperImpl` and native `SetChromeSpecificCommandLineFlags()`.
8. `patches/0008-chrome-disable-unused-services-and-widevine-dcheck.patch` — Short-circuit `OptimizationGuideKeyedServiceFactory`, `HistoryClustersServiceFactory`, `FeedServiceFactory`, and `ShoppingServiceFactory` to return `nullptr`, default Autofill/PasswordManager prefs to `false`, hard-clamp Skia Ganesh `max_resource_cache_bytes` to 24 MiB, and guard `kWidevineKeySystem` DCHECK for `enable_widevine = false`. *(Pending next Chromium 138 rebuild: null-check `FeedServiceFactory::GetForBrowserContext(profile)` in `chrome/browser/feed/android/feed_service_bridge.cc` — fixes `VitaChromium` `SIGSEGV` at `0x2c` on launch — and audit callers of `OptimizationGuideKeyedServiceFactory::GetForProfile()` (`OptimizationGuideDecider` / `PageContentAnnotations`), `HistoryClustersServiceFactory::GetForBrowserContext()`, and `ShoppingServiceFactory::GetForBrowserContext()` for missing null checks.)*
9. `patches/0009-chrome-lightweight-domain-hash-adblock-throttle.patch` — Always-on zero-heap C++ `VitaAdBlockThrottle` (~505 KiB sorted 64-bit FNV-1a domain hashes from OISD Small in `.rodata` + host-gated YouTube/Reddit ad-path rules, preserving `/sw.js`, `/api/stats/playback`, `/api/stats/qoe`) hooked in both `ChromeContentBrowserClient` and `URLLoaderThrottleProviderImpl`.
10. `patches/0010-disable-allocation-sampler.patch` — Disable in-process `HeapProfilerController` allocation sampling.
11. `patches/0011-disable-safe-browsing-default.patch` — Disable `kSafeBrowsingEnabled` by default.
12. `patches/0012-vita-sqlite-and-eager-v8-code-cache.patch` — Crash-safe `PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL; PRAGMA temp_store=MEMORY` in `sql/database.cc` and eager V8 code cache for scripts `>= 32768` bytes.

## 2. Post-138 Features Enabled by Default

Because official builds without field trials do not receive Finch configs, flip the following 12
features from `FEATURE_DISABLED_BY_DEFAULT` to `FEATURE_ENABLED_BY_DEFAULT` (in
`cc/base/features.cc`, `components/viz/common/features.cc`, `gpu/config/gpu_finch_features.cc`,
`content/public/common/content_features.cc`, and `third_party/blink/common/features.cc`):

1. `OptimizeHTMLElementUrls` (`cache_size = 100`)
2. `DeferImplInvalidation` (`frames = 4`)
3. `CompositeBGColorAnimation`
4. `FastPathNoRaster`
5. `AvoidDuplicateDelayBeginFrame`
6. `PruneOldTransferCacheEntries` *(must be paired with CL `7684855` below)*
7. `EarlyEstablishGpuChannel`
8. `SendExplicitDecodeRequestsImmediately`
9. `LowPriorityAsyncScriptExecution`
10. `ImageLoadingPrioritizationFix`
11. `EnableLazyLoadImageForInvisiblePage`
12. `AvoidTrustedParamsCopies`

## 3. Upstream Chromium Backports (12 CLs)

Fetch any CL patch from Gerrit via:

```bash
curl -s "https://chromium-review.googlesource.com/changes/<CL>/revisions/current/patch" | base64 -d
```

Apply without fuzz (`patch -p1 -F0`), dropping test-file hunks and merging any rejects by hand:

| Order | Gerrit CL | Upstream Commit | Summary / Notes |
|---:|---|---|---|
| 1 | `6632977` | `beb11ee6e2b1` | Separate selector bucket for `input[type="..."]` |
| 2 | `6632809` | `1519207fda54` | Prioritize `:focus`/`:focus-visible` selector buckets |
| 3 | `7511344` | `e05009fa9499` | Skip applying animations/transitions when none |
| 4 | `8355065` | `e95f042f9817` | Fast-path DOM event listener dispatch for callable functions |
| 5 | `6621029` | `97586ea8d4e5` | Fast-reject Bloom filter for selector subject |
| 6 | `7980013` | `3a0f3d6840bb` | Optimize URL handling in resource fetching `SetReferrer` path |
| 7 | `8425964` | `221aee1db1c5` | Fast-path standard element factories (`createElement` only) |
| 8 | `6779230` | `8197a1d67767` | Avoid `glFinish` in `LayerTreeHostImpl::ReleaseLayerTreeFrameSink` |
| 9 | `7841517` | `9b995f7ff224` | Throttle main frames after consecutive no-damage frames (enabled by default; use thresholds `360`/`60` from CL `8382300` / `3cdf1afb3871`) |
| 10 | `7041938` | `15bf5d59e1e6` | Mark tiles OOM / reschedule check for more tiles to prepare |
| 11 | `7684855` | `535983289ff5` | Enable `PurgeGpuImageDecodeCache` unconditionally (`GPU_EXPORT` in 138) |
| 12 | `8657927` | `605bc367c369` | Smaller `flat_tree::sort_and_unique` (`flat_tree.h` only; −241 KiB APK) |

*Intentionally excluded:* `8848725` (drops RGBA4444 tiles used on 512 MB devices), `7917954`, `7926348`, `6722290`, `7665715`, `8485065`.

## 4. Upstream V8 Backports (2 CLs in `src/v8`)

| Order | Gerrit CL | Upstream Commit | Summary / Notes |
|---:|---|---|---|
| 1 | `8425803` | `ff45662b8337` | ConsString fast path in `TryStringToIndexOrLookupExisting` |
| 2 | `6695384` | `ac279a7b0fd9` | Profile-guided early function context-independent compilation |

## 5. Building

Copy `common.gni` to `src/out/common.gni`.

- **Phase 1 (instrumented PGO collection)**:
  ```bash
  cp args-pgi.gn src/out/Vita-PGI/args.gn
  gn gen out/Vita-PGI
  autoninja -C out/Vita-PGI monochrome_public_apk
  ```
  Run Speedometer 3.1, YouTube, Reddit, Wikipedia, news sites, GitHub, MotionMark, and WebView on
  the Vita, dump `.profraw` via DevTools `NativeProfiling.dumpProfilingDataOfAllProcesses`, and
  merge with `llvm-profdata merge` into `src/out/pgo/vita.profdata`.

- **Phase 2 (final ThinLTO + PGO release)**:
  ```bash
  # Fetch V8 builtins PGO profiles first (required for official builds)
  python3 v8/tools/builtins-pgo/download_profiles.py download
  cp args-pgo.gn src/out/Vita-PGO/args.gn
  gn gen out/Vita-PGO
  autoninja -C out/Vita-PGO monochrome_public_apk
  ```
  Copy `out/Vita-PGO/apks/MonochromePublic.apk` to `device/sony/vita/chromium/MonochromePublic.apk`.
