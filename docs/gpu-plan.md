# GPU 경로 계획 — Adreno 725 → iOS `IOAcceleratorES` / Metal

2026-11-22. iOS 16.7.16 (20H392) 기준. 근거 로그: `build-local/logs/launchd-1.log`.

## 0. 지금 상태 (측정)

- Apple launchd → SpringBoard·backboardd 실행 중
- backboardd가 `IOAcceleratorES` 서비스를 수백 번 찾음 → 0개. 그래도 **CA 소프트웨어 렌더러로 계속 진행**:
  - `SWEET SURF: create id 2/3 1125x2436 BGRA` (IOSurface 2개, 더블 버퍼)
  - `SWEET FB: display on`, `swap 2..5 layer 0 surface 2/3` → ios-sweet의 가짜 IOMFB(`AppleCLCD`, `sweet,display` 노드, 스플래시 FB `0xB8000000`)로 출력
  - 즉 **GPU 없이도 화면은 나올 수 있음** (ios-sweet가 SM7150에서 GPU 없이 SpringBoard를 띄운 방식). 폰 화면 실제 표시 여부는 아직 눈으로 확인 안 함
- QuartzCore 안에 CPU 렌더러 존재 (`"CoreAnimation: Software renderer! Simulating crash!"`, `"... too large for software renderer"`)

## 1. iOS가 GPU를 찾는 방식 (dyld 캐시 문자열로 확인)

```
IOServiceMatching("IOAcceleratorES")         Metal, QuartzCore, OpenGLES, SpriteKit, SceneKit, IOGPU ...
  → IORegistryEntryCreateCFProperty(acc, "MetalPluginName")   Metal, IOGPU
  → /System/Library/Extensions/<MetalPluginName>.bundle        (실기기: AGXMetalA11.bundle)
  → bundle의 principal class → MTLDevice
```

- iPhone X 루트에는 `AGXMetalA11.bundle`(Apple GPU 전용 드라이버)와 `AppleMetalGLRenderer.bundle`(GLES-on-Metal)이 있음. iOS 16 QuartzCore는 Metal 경로만 씀 (GLES 렌더 경로 없음)
- 그래서 우리가 만들 것은 정확히 두 개:
  1. **커널**: `IOAcceleratorES` 클래스(또는 그 하위 클래스) 서비스 + `MetalPluginName = "MarbleMetal"` + 우리 user client
  2. **유저**: `/System/Library/Extensions/MarbleMetal.bundle` — MTLDevice 구현, 커널 user client로 Adreno에 명령 제출
- AGX 명령/셰이더를 Adreno로 번역하는 방식(AGXMetalA11을 그대로 쓰는 방식)은 하지 않음: AGX ISA·명령 포맷 비공개, 번역 비용이 Metal 직접 구현보다 큼

## 2. 단계

각 단계는 USB 로그/USB 셸로 독립 검증 가능하게 자름. 위험이 큰 것부터 앞에 둠.

### G0. 소프트웨어 화면 확인 (작음, 바로)
- 지금 이미지로 부팅 → 폰 화면에 SpringBoard(잠금 화면 등)가 보이는지 확인. 안 보이면 marble 패널 경로(스플래시 FB stride 4320, DSC video 모드, 1125x2436 → 1080x2400 크롭) 점검
- `sweetfb_hz` 기본 10 Hz. 이게 GPU 작업 전 기준선(fps, CPU 사용)
- 목적: GPU 작업 중에도 항상 돌아갈 수 있는 화면 확보

### G1. 커널 Adreno 기동 (큼, 핵심 위험)
레퍼런스: Linux `drivers/gpu/drm/msm/adreno/a6xx_gpu.c`·`a6xx_gmu.c`·`a7xx` 경로(A730 = 같은 gen1 계열), downstream kgsl(`gen7_*`), UniXNU A740 드라이버
1. 전원: GPU_CC GDSC(cx/gx), gpucc 클럭, RPMh 투표(GFX/MX 레일) — USB 때 GCC를 직접 만진 방식과 같은 방법
2. 펌웨어: SQE(`a730_sqe.fw` 계열), GMU(`gmu_gen70000.bin` 계열), zap 셰이더 (`a725_zap.mdt/.b0x` 추정). **파일명은 Android `/vendor/firmware`와 dmesg로 확인 필요** (inventory §12-4, 아직 미실행). 펌웨어는 재배포 불가 → `build-local/`에만, 셸 페이로드에 실어 전달
3. **zap 셰이더 = SCM PAS 호출** (`qcom_scm_pas_init_image/mem_setup/auth_and_reset`, TZ SMC). 이게 안 되면 CP가 보안 모드를 못 벗어남 → 이 단계에서 가장 먼저 시험 (PSCI SMC는 이미 동작)
4. GMU 부팅 → HFI 큐 → GX 켜기 → CP 시작 → 링버퍼에 `CP_NOP` + `CP_MEM_WRITE`(scratch) → 메모리 값으로 성공 판정
5. SMMU: 첫 버전은 GPU 컨텍스트 하나 + 전역 페이지 테이블 (프로세스별 TTBR 전환은 나중). Gunyah 하이퍼바이저가 stage-2를 쥐고 있음 → stage-1만 프로그래밍
- 완료 기준: 커널 로그 `MARBLE GPU: CP scratch 0xDEADBEEF` + 펜스 인터럽트 수신

### G2. 유저 클라이언트 + Mesa freedreno 백엔드 (중간)
- `MarbleGPUUserClient`: kgsl 비슷한 최소 ABI — BO 할당/매핑(GPU VA + 유저 VA), IOSurface → BO 가져오기(같은 물리 페이지), 명령 제출(IB 목록), 펜스 대기
- Mesa freedreno 드라이버에는 msm(drm)/kgsl/virtio 백엔드가 있음 → kgsl 백엔드를 본떠 **IOKit 백엔드** 추가. 명령 스트림 생성(fd_ringbuffer, a7xx 레지스터 DB)은 Mesa 것을 그대로 사용
- 시험 프로그램(msh `run`): BO를 GPU blit/clear로 채우고 CPU로 읽어 확인 → IOSurface에 clear해서 화면에 보이기
- 완료 기준: GPU가 그린 사각형이 SWEET FB 화면에 보임

### G3. MarbleMetal 프로브 번들 (작음, G1과 병행 가능)
- 커널에 GPU 없이도 `IOAcceleratorES` 서비스만 등록(`MetalPluginName=MarbleMetal`) → 번들이 로드되는지, Metal이 어떤 생성자/프로퍼티를 요구하는지 확인
- 번들의 MTLDevice/큐/버퍼/텍스처/파이프라인 객체는 모든 메시지를 USB 로그에 기록하는 스텁 → **QuartzCore가 실제로 쓰는 Metal API 목록과 셰이더 목록 측정**
- 먼저 확인할 위험: backboardd에 ad-hoc 서명 번들 로드 (라이브러리 검증). ios-sweet AMFI 대체(0025/0035/0036)로 될 가능성이 높지만 미검증
- 실패 시 CA는 다시 소프트웨어 렌더러로 돌아가는지도 확인 (G0 화면 유지가 조건)

### G4. 셰이더 컴파일러: AIR → Adreno (가장 큼)
- Metal 셰이더는 metallib 안의 **AIR (Apple LLVM 비트코드)**. 실기기는 MTLCompilerService가 AIR → GPU 바이너리로 컴파일
- 경로: AIR(LLVM IR) → 우리 변환기 → **NIR** → Mesa `ir3` → Adreno a7xx 바이너리
  - 후보 A: AIR → SPIR-V (LLVM 기반 변환) → Mesa `spirv_to_nir`
  - 후보 B: AIR → NIR 직접 (llvm 비트코드 리더 + air.* 인트린식 매핑)
  - 첫 목표는 G3에서 측정한 QuartzCore 셰이더 집합만 (범용 Metal 아님)
- 빌드: 호스트(Mac)에서 미리 컴파일해 캐시로 넣는 방식부터 → 기기 내 컴파일은 나중

### G5. QuartzCore 렌더링을 MarbleMetal로 (큼)
- G3 측정 목록대로 MTLDevice/CommandQueue/RenderCommandEncoder/BlitCommandEncoder/Texture(IOSurface 기반)/Buffer/Fence 구현 → Mesa freedreno(G2)로 실행
- 완료 기준: backboardd가 `IOAcceleratorES` 1개를 찾고, SpringBoard가 GPU로 합성되어 표시. 소프트웨어 대비 fps·CPU 측정
- 이후: 앱용 Metal 범위 확대, 17/26 단계에서 Metal ABI 변화 추적

## 3. 순서와 병행

```
G0 ─┬─ G1 (커널 Adreno) ── G2 (user client + Mesa) ──┐
    └─ G3 (프로브 번들) ── G4 (AIR→NIR→ir3) ─────────┴─ G5 (CA on GPU)
```
- G1과 G3은 서로 독립 → 동시에 진행 가능
- 첫 작업 추천: **G0 확인 → G1-3(zap/SCM PAS) 시험**. zap이 막히면 전체 경로가 막히므로 가장 먼저 위험을 확인

## 4. 미리 필요한 것 (사용자 쪽)

- **확인됨 (2026-11-22, `adb bugreport`의 dmesg, 루트 없이):** kgsl이 요청하는 파일 = `a730_sqe.fw`, `gmu_gen70000.bin`, `a730_zap.mdt` + `a730_zap.b01`/`.b02` (A725도 A730 펌웨어 사용). 클럭 드라이버 `gpucc-waipio` (SM8450), SMMU `3da0000.kgsl-smmu` (컨텍스트: gfx3d_user/lpac/secure), GMU `3d68000`, GPU `3d00000`. `/vendor/firmware`는 shell 권한으로 목록·읽기 불가 → 파일 확보는 루트 또는 stock ROM의 vendor 이미지 필요
- 참고: 지금 Android는 Samsung One UI 포트 ROM (빌드 prop이 SM-S911N로 보임). 실기기는 `ro.product.vendor.device=marble`, `ro.soc.model=SM7475`
- **펌웨어 확보 ✅ (2026-11-22):** 폰 vendor와 같은 빌드인 공식 OTA `marble_global-ota_full-OS3.0.4.0.VMRMIXM-user-15.0-38f732ce3d.zip`(Xiaomi CDN, 5.7 GB)에서 `tools/payload_remote.py`로 HTTP range 요청만 써서 `vendor`(EROFS, 1.5 GiB)만 받음 → `dump.erofs`(brew `erofs-utils`)로 `/firmware/`에서 추출 → `build-local/fw/gpu/` (재배포 불가, 커밋 안 함)
  - `a730_sqe.fw` 74,676 B, `gmu_gen70000.bin` 57,272 B, `a730_zap.mdt` 4,044 B + `.b00`/`.b01`/`.b02`, 합친 `a730_zap.mbn` 12,088 B (PAS에 그대로 넘기기 좋음), `a730_zap.elf`
- Android 부팅 상태에서 (루트 필요): GPU 펌웨어 파일명·dmesg (`kgsl|adreno|gmu|sqe|zap`), `/vendor/firmware`에서 해당 파일 복사 → `build-local/fw/`
- 현재 폰이 Android 초기화 상태라 루트(Magisk)가 없으면, `/vendor`는 루트 없이도 읽힘 (`adb shell ls /vendor/firmware`, `adb pull`) — dmesg만 루트 필요

## 5. 위험

| 위험 | 영향 | 대응 |
|---|---|---|
| zap 셰이더 PAS 인증 실패 | GPU 전체 불가 | G1 맨 처음 시험. Linux 실패 경로(`SECVID_TRUST_CNTL`) 확인 |
| GMU/RPMh 투표 없이 GX 레일 안 켜짐 | G1 지연 | RPMh TCS 쓰기 최소 구현 (cmd-db 파싱) |
| 번들 라이브러리 검증 | G3 불가 | AMFI 대체 패치에 LV 우회 추가 |
| QuartzCore가 Metal 고급 기능 요구 (tile memory 등 Apple GPU 전용) | G5 범위 증가 | G3 측정으로 조기 파악, 필요 시 MTLDevice가 기능 미지원 보고 |
| AIR 비트코드 포맷 (Apple LLVM 버전) | G4 | 호스트 Xcode의 metal 도구체인 버전과 맞춰 파싱 |

## 6. 결과 기록

### 2026-11-22 — G1-3 zap 셰이더 TrustZone 인증 ✅ (`build-local/logs/zap-3.log`)

- 방법: shim(`shim.zaptest=yes`, MMU/캐시 꺼짐, XNU 전)에서 SCM PAS 호출. `tools/zapblob.py`가 `a730_zap.mdt`+`.b01`을 MARBLZAP blob으로 묶어 initrd로 전달 (`make -C shim zaptest`). header v4라 initrd 앞에 vendor_boot 램디스크가 붙음 → blob을 스캔해서 찾음 (바이트 단위 읽기)
- zap ELF: 로드 세그먼트 1개 (p_paddr 0x1000, 0x8bc B, relocatable), 해시 세그먼트는 .mdt에 포함 → metadata = .mdt 전체 4,044 B
- DT(ukee, vendor_boot의 `Ukee SoC` DTB, msm-id 0x24f): `gpu_microcode_region@8b91a000` 크기 0x2000, no-map, kgsl 노드 `zap-shader { memory-region }`
- 호출과 결과 (SMC64 std, owner SIP, x0 = 0x420002NN, NN = cmd):
  - `SMCCC_VERSION` = 1.1
  - `IS_CALL_AVAIL` PAS_INIT_IMAGE / MEM_SETUP / AUTH_AND_RESET = 모두 1
  - `PAS_IS_SUPPORTED(13)` = **0** (그래도 진행. upstream/kgsl zap 경로는 이 질의를 안 씀)
  - `PAS_INIT_IMAGE(13, meta@0xa812d000)` = 0 → `PAS_MEM_SETUP(13, 0x8b91a000, 0x1000)` = 0 → 세그먼트 복사 → `PAS_AUTH_AND_RESET(13)` = **0**
- 의미: Gunyah 아래 EL1의 우리 코드에서 TZ가 Xiaomi 서명 zap을 받아들임 → GPU가 보안 모드를 벗어날 길이 열림. 실제 효과(CP_SET_SECURE_MODE 후 CP가 비보안 명령을 실행)는 G1-4에서 확인
- 다음: G1-1/2 GPU 전원(GDSC cx/gx, gpucc 클럭, RPMh GFX/MX 투표) + GMU 펌웨어 부팅. XNU 안에서 할지, shim에서 먼저 할지 결정 필요 (shim이 빠른 실험에 유리)

### 2026-11-22 — G1 1단계 (XNU 1011): zap + CX 전원 + GMU 레지스터 ✅ (`build-local/logs/gpu-1..3.log`)

- `xnu/marble-patches/1011-marble-gpu-bringup.patch`: `bsd/dev/marble_gpu.c`, IOFindBSDRoot에서 USB 로그 직후 실행 (boot-arg `marblegpu=1`). 펌웨어는 ADT `/arm-io/marble-gpu` (`zap`/`sqe`/`gmu`, `tools/mkadt_marble.py --gpu-fw`). 이미지: `make -C shim xnu-gpu XNU_KERNEL=…` (로컬 전용, 펌웨어 포함)
- **zap (XNU 안에서) 통과**, 두 가지 수정 필요했음:
  1. metadata가 XNU 메모리(0x841fb4000, 4 GiB 위)에 있으면 `PAS_INIT_IMAGE` = 0xffcffff6 → zap 영역의 남는 두 번째 페이지(0x8b91b000)에 넣음 (zap은 0x1000만 씀)
  2. 인터럽트가 켜진 XNU에서는 TZ가 `a0 = 1` (QCOM_SCM_INTERRUPTED) 반환 → Linux처럼 `x0 = 1` + 돌려받은 `x6`로 재호출 (2회 재개 후 완료)
- **CX 전원 영역 켜짐**: `GPU_CC_CX_GDSCR` 0x0022f001 → 0xf8282800, `GDS_HW_CTRL` bit31 on. GCC gpll0 투표·memnoc/snoc_dvm/axi, GPU_CC cxo/cx_gmu(200 MHz = GPLL0 div /1.5, RCG cfg 0x602)/hub_cx_int/smmu 투표 켜짐. ahb/cxo_aon CBCR는 0으로 읽힘 (하드웨어 제어로 보임, OFF 비트 0)
- **GMU 레지스터 읽힘 (버스 멈춤 없음)**: `CM3_SYSRESET` = 1 (리셋 유지 상태, 정상), FW_INIT/버전/HFI = 0, ITCM/DTCM 읽기 가능
- **GMU 펌웨어 구조** (`gmu_gen70000.bin`, 15 블록): 헤더 블록 11개 + 데이터: ITCM 476 B (addr 0), DTCM 40+24 B (0x10007f98/0x10007fdc), **GMU VA 0x4000에 56,492 B** (icache, ITCM 16 KiB 밖) + type 7 예약 2개 (0x60000000, 0x60001000, 각 4 KiB)
  - → GMU 부팅에는 **GMU용 SMMU 컨텍스트**(adreno_smmu `0x3da0000`, GMU 스트림)와 GMU VA 0x4000/0x60000000 매핑이 필요 (Linux `a6xx_gmu_memory_probe`: icache 0x4000 크기 256K-16K 등)
- 부팅은 그대로 msh까지 진행
- 다음 (G1 2단계): GMU SMMU 컨텍스트 + GMU 메모리 → 펌웨어 로드 → CM3 리셋 해제 → `FW_INIT_RESULT` 확인 → HFI. 참고: ios-sweet에 `bsd/dev/sweet_rpmh.c`가 있음 (GX 투표 때 참고)

### 2026-11-22 — G1 2단계 (XNU 1012): GMU 펌웨어 부팅 ✅ (`build-local/logs/gmu-1..3.log`)

- `xnu/marble-patches/1012-marble-gmu-boot.patch` (1011 위에): kgsl-smmu GMU 컨텍스트 + GMU 메모리 + Linux a7xx 순서의 GMU 부팅. `marblegpu=1`이면 결과 확인 후 CM3를 다시 리셋, `=2`면 계속 실행
- **kgsl-smmu** (`0x3da0000`, qsmmu-v500, secure 쪽이 전역 초기화): sCR0 0x002a0406, SMR 24개, CB 22개, 4 KiB 페이지 ×32, OAS 36비트. 부트 체인이 남긴 유효 SMR 없음 → **SMR 23 + CB 21**을 GMU(스트림 5, mask 0x400)에 할당. stage 1 AArch64, 4 KiB 그래뉼, T0SZ 32, 페이지는 normal non-cacheable
- **GMU 메모리** (연속 18 MiB 한 덩어리): icache VA 0x4000 (16 MiB-16 KiB, Linux와 같음), dummy 0x60000000, log 0x60004000, HFI 0x60008000, debug 0x60400000
- 시도 3번:
  1. icache 2 MiB만 매핑 → GMU가 VA **0x300000** 읽기에서 변환 폴트 (fw 헤더 블록에 0x100000/0x200000/0x300000 영역) → Linux처럼 16 MiB로
  2. icache를 EL0 쓰기 가능(AP=01)으로 매핑 → **0x4000 명령어 페치에서 권한 폴트** (fsynr0 IND+PNU; AArch64는 EL0 쓰기 가능 페이지를 EL1에서 실행 불가) → icache는 Linux `IOMMU_PRIV`처럼 AP=00
  3. ✅ `FW_INIT_RESULT` = **0x100**, 2.1 ms. GMU 로그 버퍼에 기록 있음 (`00000021 000422e9 00000001`), `GENERAL_9` = 4, SMMU 폴트 없음
- RSC/PDC: Linux `a6xx_gmu_rpmh_init`의 a7xx 경로 (RSCC `0x3d50000`, PDC `0xb290000`: a7xx는 PDC 시퀀스가 AOP에 있어 시작 주소·enable만). 콜드 부트라 `rpmh_start`는 Linux처럼 생략
- 부팅 레지스터: FAL 투표, CX_MISC TCM 유지, BOOT_CONFIG 2, HFI 테이블 주소, AHB fence (0x32/0x8a0), CM3_CFG 0x4052, chipid 0x07030200 (A725 0x07030002를 GMU 형식으로), log 주소, GBIF QSB 0x71620 ×4, SYS_BUS/ICACHE/DCACHE_CONFIG 1
- 다음 (G1 3단계): **HFI** — 큐 테이블 초기화(지금은 0), HFI 시작, GMU에 GX 전원(OOB GPU set) 요청 → GX GDSC/GFX 레일 켜짐 확인 → GPU 레지스터(RBBM) 읽기. 그다음 SQE 로드 + CP 시작 + zap(CP_SET_SECURE_MODE)

### 2026-11-22 — G1 3단계 (XNU 1013): HFI + GX 전원 ✅ (`build-local/logs/hfi-1..3.log`)

- `xnu/marble-patches/1013-marble-gmu-hfi-gx.patch` (1012 위에)
- **cmd-db** (`0x80860000`, AOP의 RPMh 리소스 사전, magic `db30030c`) 직접 파싱: `gfx.lvl` 14개 (0 48 56 64 80 96 128 144 …), `mx.lvl` 9, `cx.lvl` 10, `gmxc.lvl` 없음; BCM 주소 SH0 0x50004, MC0 0x50000, ACV 0x50058, CN0 0x50038
- **HFI** (Linux a6xx_hfi.c): 큐 테이블 (명령/응답/디버그, 각 4 KiB, GMU 부팅 전에 초기화) → perf table (DT GPU 레벨 220–580 MHz 7개 + off, GMU 200 MHz; ARC 투표 `00300201` … `00900207`) → A730 bw table (12 레벨) → core fw start → start → **GX_BW_PERF_VOTE** (perf 1 = 220 MHz, bw 0). 전부 ack 0, 100–300 µs
- **OOB GPU_SET** (요청 bit 30 / ack bit 31):
  - 처음엔 perf vote 없이 보냄 → 1초 동안 ack 없음. GMU가 GX GDSC를 켜기 시작(`0x0022f001` → `0x68222000`)했지만 power-up 미완료, GMU RSC TCS는 전부 idle → GMU가 GFX 레일 투표를 안 한 것
  - Linux처럼 HFI 시작 직후 `GX_BW_PERF_VOTE`를 보내니 → **100 µs 만에 ack**
- **GX 켜짐**: GX GDSCR `0xf8222800` (PWR_ON), CFG power-up complete = 1, SPTPRAC 상태 0. **GPU 코어 레지스터 첫 읽기**: `RBBM_STATUS` = 0x00000001, `RBBM_INT_0_STATUS` = 0, `CP_SQE_INSTR_BASE` = 0
- `marblegpu=1`은 끝나면 CM3를 다시 리셋 (GX는 켜진 채)
- 다음 (G1 4단계): SQE(`a730_sqe.fw`)를 GPU 메모리에 올리고 CP 시작 → 링버퍼에 NOP + 메모리 쓰기 → zap (`CP_SET_SECURE_MODE`) → GPU용 SMMU 컨텍스트(스트림 0, gfx3d_user)도 필요

### 2026-11-22 — G1 4단계 (XNU 1014): CP 기동 — 리셋 문제까지 (1015에서 해결) (`build-local/logs/cp-1..5.log`)

- `xnu/marble-patches/1014-marble-cp-bringup.patch` (1013 위에): GPU 스트림 0을 GMU와 같은 CB 21에 (SMR 22), GPU VA 0x40000000 링 32 KiB / 0x40008000 scratch / 0x40010000 SQE (파일 첫 dword 제외, Linux `adreno_fw_create_bo`), hw_init의 a7xx 필수 부분, CP_SQE_CNTL, `CP_THREAD_CONTROL` + `CP_ME_INIT` (빈 power-up 리스트), `CP_MEM_WRITE` 시험, `CP_SET_SECURE_MODE 0`(zap) 후 재시험. `sweet_usb_log_ready()` 추가: GPU 코드가 USB 로그 연결을 기다리고 `@` 체크포인트마다 60 ms 쉼 (멈춰도 로그가 남게)
- cp-1/2: 로그 0바이트, 폰 응답 없음 → 원인은 USB 연결 전에 일어난 패닉이었음 (cp-3에서 확인)
- cp-3: **kernel data abort** — GMU 부팅·GX 켜진 뒤 SMMU `SMR(23)` 읽기 (GR0 0x85c)에서 외부 abort. CB 레지스터와 sGFSR는 계속 읽힘 → **GMU/GPU 스트림 SMR/S2CR를 처음 SMMU 설정 때 둘 다 쓰고, GPU 버퍼도 그때 매핑**하도록 변경
- cp-4: SQE 시작됨 (`RBBM_STATUS` 0x00c00015) → SMMU **권한 폴트, 명령어 페치 0x40010000** (SQE; APRIV로 CP가 특권 페치) → SQE 매핑을 AP=00(특권 전용)으로. ME_INIT은 rptr 0/10에서 멈춤, CP_INTERRUPT_STATUS 0x80
- cp-5: SMMU 폴트 없이 SQE 실행 → **`CP_SQE_CNTL = 1` 후 수 ms 안에 폰 전체 리셋** (패닉 로그 없음, USB I/O 에러, Android로 부팅). 폴트 때는 리셋이 없었으니 SQE가 더 진행해서 하드웨어/TZ 리셋을 부른 것으로 보임
  - 후보: 보안 모드(SECVID_TRUST 1) 상태의 CP 접근이 XPU 위반을 일으킴 / Linux hw_init에서 생략한 부분 (CP_PROTECT, hwcg, RBBM_INT_0_MASK, power-up 리스트, LPAC/BV 설정) / 다운스트림 kgsl gen7의 시작 순서 차이
  - 다음: 다운스트림 kgsl `gen7_hw_init` / `gen7_rb_start` / `gen7_gmu` 순서와 비교, Linux hw_init 생략분을 단계적으로 추가하며 재시험

### 2026-11-22 — G1 4단계 완료 (XNU 1015): **GPU가 명령을 실행하고 메모리에 씀** ✅ (`build-local/logs/cp-6..13.log`)

- `xnu/marble-patches/1015-marble-cp-runs.patch` (1014 위에)
- **리셋 원인 = LPAC SMMU aperture.** 다운스트림 kgsl(`kgsl_iommu.c`)은 `qcom_scm_kgsl_set_smmu_aperture(cb)`와 **`qcom_scm_kgsl_set_smmu_lpac_aperture(cb)`**를 둘 다 부름 (SCM svc MP 0x0c, cmd 0x1b, arg0 = `0xffff0000 | aperture_reg << 8 | cb`, aperture_reg 0 = BR, 1 = LPAC). upstream Linux는 0번만. LPAC aperture를 안 열면 SQE 시작 후 100 ms 안에 PS_HOLD 웜 리셋 (TZ)
- 지금 구성: GMU 스트림 5 → CB 21, GPU 스트림 0 → **CB 0** (aperture 0), LPAC 스트림 1 → **CB 1** (lpac aperture), 세 CB 모두 같은 페이지 테이블
- 리셋을 좁힌 과정 (모두 아니었음): GPU DDR 투표(GX_BW_PERF_VOTE bw 6, 유지), kgsl gen7_4_0 레지스터 (CP_CHICKEN_DBG, NC_MODE, GBIF, hang detect — 유지), zap 로드를 ME_INIT 뒤로 (kgsl/Linux 순서, 유지), BR aperture만 (Linux), HWCG 67개 + GMU AO CGC (유지), GMU CM3 리셋 상태에서 SQE 시작 (`marblegpu_exp=1`, 여전히 리셋 → GMU 무관), SQE 시작 후 레지스터 접근 없이 2 초 (`marblegpu_exp=2`, 여전히 리셋 → SQE 자체). Android dmesg의 PMIC PON 로그: `Reset Trigger: PS_HOLD, WARM_RESET`
- 결과 (cp-13, 실험 플래그 없음):
  - SQE 시작 `RBBM_STATUS` 0x00c00015 → `CP_ME_INIT` 10 µs (rptr 10/10)
  - `CP_MEM_WRITE` (보안 모드) → GPU VA 0x40008100 = **0xdeadbeef**
  - zap: PAS 3단계 0/0 → `CP_SET_SECURE_MODE 0` 30 µs → `RBBM_SECVID_TRUST_CNTL` = 0
  - `CP_MEM_WRITE` (비보안) → 0x40008200 = **0xcafef00d**
  - SMMU 폴트 없음
- 다음: CP 인터럽트/펜스 (GPU 인터럽트를 GIC로), 그다음 G2 (유저 클라이언트 + Mesa freedreno IOKit 백엔드) / G3 (MarbleMetal 프로브 번들)

### 2026-11-22 — G3 Metal 프로브 1단계 (XNU 1016): 번들이 backboardd에 로드되고 Metal이 장치를 만듦 (진행 중) (`build-local/logs/metal-1..5.log`)

- `xnu/marble-patches/1016-marble-metal-probe.patch`:
  - `iokit/Kernel/arm/MarbleAccelerator.cpp`: `IOAcceleratorES` 클래스 + `MarbleAccelerator` (boot-arg `marblemetal=1`일 때만 등록), `MetalPluginName = MarbleMetal`, `MetalPluginClassName = MarbleMetalDevice`. user client는 모든 호출을 받아 출력 0, (type, selector)별 첫 호출 로그
  - `bsd/dev/marble_files.c` + `bsd_init.c` 훅 + `vfs_syscalls.c`의 `marble_kmkdir`: ADT `/marble-files`에 담긴 파일 트리를 루트 마운트 직후(`rootrw=1`) 커널이 설치 → 호스트에서 폰 루트로 파일을 넣는 경로 (번들, 새 msh)
- `tools/mkadt_marble.py --install DIR`, `make -C shim xnu-metal [METAL_INIT=launchd|msh]` (번들 + 새 msh를 `build-local/install-metal`에 모아 ADT로)
- `userland/marblemetal`: 프로브 번들 (`MarbleMetalDevice`). 모르는 셀렉터는 처음 쓰일 때 로그 + 0/nil 반환 스텁을 붙임. stderr는 SWEET 커널이 콘솔로 보냄 (`|backboardd| MMTL ...`)
- msh: `put PATH OCTAL` (콘솔로 hex 줄 수신) 추가 — 폰의 msh 교체는 위 ADT 설치로 해결
- 반복 결과 (각 단계가 Metal의 요구 하나씩을 드러냄):
  1. metal-1: IOAcceleratorES 발견 (`-> 1 found`), **AMFI가 ad-hoc 번들 로드 허용**, 그러나 `initWithAcceleratorPort:` 안 옴 → Metal `getMetalPluginClassForService`가 `[cls isSubclassOfClass:[_MTLDevice class]]`를 요구 (Metal 디스어셈블로 확인)
  2. metal-2: `_MTLDevice` 하위 클래스로 → `-[_MTLDevice initWithAcceleratorPort:]`는 추상 (unrecognized selector)
  3. metal-3: `[super init]` → `MTLAddDevice`: `conformsToProtocol:@protocol(MTLDevice)` assert
  4. metal-4: 런타임 `class_addProtocol` → 다음 assert `MTLDeviceSPI`
  5. metal-5: `MTLDevice*` 프로토콜 전부 추가 → 장치 등록 통과. 이후 호출 순서: `-featureProfile`, `-maxBufferLength` → (스텁 0 반환) → SIGSEGV
- 이 모드에선 backboardd가 크래시 루프 → 화면/SpringBoard 안 됨 (프로브 전용, `marblemetal=1`일 때만)
- 다음: 프로퍼티 getter에 그럴듯한 값 (AGX A11 기준) 반환, 크래시 주소 심볼화, `_MTLDevice`가 구현한 메서드도 로그 (상속 메서드 트램펄린) → CoreAnimation이 장치에 요구하는 API 목록 완성

### 2026-11-22 — G3 Metal 프로브 2단계: CoreAnimation이 쓰는 Metal API 측정 ✅ (`build-local/logs/metal-6..9.log`)

- 프로브 번들 개선 (`userland/marblemetal/MarbleMetal.m`):
  - 모르는 셀렉터의 **실제 타입**을 Metal 프로토콜에서 조회 (`_protocol_getMethodTypeEncoding`) → 타입에 맞는 스텁: `id<MTLxxx>`는 그 프로토콜을 따르는 새 프로브 객체 (호출 체인이 이어짐), 정수는 이름으로 그럴듯한 한계값, BOOL은 NO, 구조체는 크기별 스텁
  - `_MTLDevice`가 이미 구현한 메서드 (추상: nil/예외)도 가로채도록 로드 시 MTLDevice/MTLDeviceSPI 메서드 491개를 우리 클래스에 스텁으로 덮어씀 (NSObject 것 제외). metal-7에서 CA가 `-newCommandQueue` nil을 받아 `new_metal_context` 실패 → `CA::WindowServer::EAGLServer::renderer()` null 역참조였음
  - 프로브 객체의 `-device`는 진짜 장치를 돌려줌 (CA가 큐와 장치 일치 검사)
  - `+bundleForClass`가 `[NSBundle bundleForClass:]`를 부르면 무한 재귀 (metal-6, 스택 오버플로) → 경로로 번들 반환
- **결과 (metal-8/9): backboardd가 프로브 장치로 크래시 없이 계속 돎.** CA 초기화 순서:
  1. 장치 기능 질의 ~181개 (`supports*`), `featureProfile`, `argumentBuffersSupport`, `maxBufferLength` 등 한계값
  2. `newCommandQueue` (+ `setLabel:`, `setSubmissionQueue:`, `setCompletionQueue:`, `setGPUPriority:`), `newDepthStencilStateWithDescriptor:`
  3. `newLibraryWithURL: QuartzCore.framework/default.metallib`, **`newPipelineLibraryWithFilePath: QuartzCore.framework/default.pipelinelib`** + `setDisableRunTimeCompilation:YES`
  4. **이름으로 렌더 파이프라인 21개**: `P0081Xm_A2Xghfc`, `PBGRAXm_Tds4A2Xhf_Isrc`, `PBGRAXm_Tn11A2Xhf_Isrc`, `PRGBAXm_A2Xghfc`, `PL555Xm_A2Xghfc` … (`newRenderPipelineStateWithName:options:reflection:error:`)
  5. `newTextureWithDescriptor:` (14+), `newTextureWithDescriptor:iosurface:plane:` (화면 IOSurface), `newBufferWithLength:options:`, `newBufferWithBytesNoCopy:…`, `replaceRegion:…withBytes:…`
  6. 매 프레임: `commandQueue commandBuffer` → `renderCommandEncoderWithDescriptor:` / `blitCommandEncoder` → `enqueue`, `addScheduledHandler:`, `addCompletedHandler:`
  - 그 밖에 `HDRProcessing.framework/default.metallib`
- **`default.pipelinelib`은 디렉터리**: `functions` (헤더 `LPPM`, 셰이더 IR, `air.` 인트린식 878개), `pipelines.desc` (파이프라인 1,079개: 이름 → `com.apple.coreanimation.vert.*`/`frag.*` 함수 + 형식), GPU 세대별 AGX 바이너리 `pipelines.g4p … g15p` (A11 = `g10p`). → **G4 범위가 정해짐**: `pipelines.desc` + `functions`(AIR)로 CA 파이프라인을 Adreno용으로 미리 컴파일해 우리 장치가 이름으로 내주면 됨 (런타임 컴파일 불필요)
- 아직 안 된 것: `MTLRenderCommandEncoder`/`MTLBlitCommandEncoder` 등은 이 프로세스에 프로토콜이 등록돼 있지 않아 nil 반환 → 인코더 단계의 API(draw/blit 호출)는 다음 프로브에서. SpringBoard도 이 모드에서 abort (원인 미확인)

### 2026-11-22 — G3 프로브 3단계: 인코더 단계 측정 ✅ (`build-local/logs/metal-10..11.log`)

- 인코더 프로토콜(`MTLRenderCommandEncoder`, `MTLBlitCommandEncoder`, …)은 그것을 채택한 이미지(AGX 드라이버, SceneKit 등)에만 정의돼 있어 backboardd에선 `objc_getProtocol`이 nil. RenderBox를 dlopen해도 정의 안 됨 → 빈 프로토콜을 런타임에 등록해 체인을 이어감 (타입 없는 스텁, 이름만 기록)
- metal-10: `MTLBuffer -contents`가 NULL → CA가 거기 써서 크래시 → 버퍼에 실제 메모리 (`newBufferWithLength:`/`WithBytes:`/`WithBytesNoCopy:`, `contents`/`length`/`gpuAddress`)
- metal-11: **backboardd가 프로브 장치로 처음부터 끝까지 안정적으로 돎** (PID 하나)
- 첫 합성 사이클에서 CA가 하는 일 (metal-10, 사이클당 횟수):
  - 렌더 패스 7개 (`renderCommandEncoderWithDescriptor:`), 대부분 내용 없이 `endEncoding` (프로브라 그릴 레이어 없음); 하나는 `setLabel:`, `setViewport:`, `setScissorRect:`, `setRenderPipelineState:` 후 종료
  - 블릿 2개: `copyFromTexture:…toTexture:…` 8회, `generateMipmapsForTexture:` 1회
  - 그 밖: `replaceRegion:` 3회, `newRenderPipelineStateWithDescriptor:error:` (런타임 디스크립터 파이프라인도 1개), `newDepthStencilStateWithDescriptor:`, `commandBuffer enqueue` + `addCompletedHandler:`
  - draw 호출 자체는 아직 안 나옴 (그릴 레이어가 없음 → SpringBoard가 떠야 나옴)
- **SpringBoard**: backboardd가 막히지 않으니 더 진행했다가 UIKit에서 abort: `Failed to load bounding path bitmap data from the asset manager for asset name: BoundingPathBitmap-1125x2436-375x812-3.00x` (`_UIScreenComplexBoundingPathUtilities`), 직전에 `AGXAccelerator` 서비스를 찾음 (→ 없음). Metal과 별개의 SpringBoard 기동 과제 (에셋 카탈로그의 장치 특성 선택)
- 정리: CA가 Metal 장치에 요구하는 것 = 기능/한계값 질의, 큐/커맨드 버퍼/완료 핸들러, 텍스처 (IOSurface 기반 포함) + `replaceRegion`, 버퍼 (CPU 접근), 이름 기반 파이프라인 21개 + 디스크립터 파이프라인, depth-stencil 상태, 렌더 인코더 (viewport/scissor/pipeline/…/draw), 블릿 (텍스처 복사, 밉맵)

### 2026-11-22 — SpringBoard 기동 + draw 호출 측정 ✅ (`build-local/logs/sb-*.log`)

- **원인**: ADT에 `/product` 노드가 없었음. libMobileGestalt가 `IODeviceTree:/product`에서 artwork/graphics 특성(`artwork-device-subtype`, `artwork-scale-factor`, `artwork-device-idiom`, `graphics-featureset-class`, `home-button-type`, `display-corner-radius` …)을 읽는데 없으니 UIKit 에셋 조회 실패 → `Failed to load bounding path bitmap … BoundingPathBitmap-1125x2436-375x812-3.00x` (`_UIScreenComplexBoundingPathUtilities`) → SpringBoard abort 루프
  - Metal 프로브와 무관 (프로브 없이도, 예전 커널로도 같은 크래시: sb-base2, sb-old). 첫 launchd 부팅(launchd-1)에서 안 보였던 건 SpringBoard가 그 지점까지 안 갔기 때문으로 보임
- **수정**: ios-sweet `mkadt.py`의 `d22ap_product()`(실제 D22AP 디바이스 트리의 `/product` 복사)를 쓰도록 `mkadt_marble.py`가 `build-local/ipsw/dt/d22ap.adt`를 넘김. 파일: IPSW의 `Firmware/all_flash/DeviceTree.d22ap.im4p` → `ipsw img4 im4p extract` (Apple 파일, git 밖). 없으면 손으로 쓴 최소 노드. 참고: 실제 값은 `artwork-device-idiom = phone` (내 추측 `iphone`은 틀렸음)
- **소프트웨어 렌더링 부팅** (`make -C shim xnu-ui`, Metal 프로브 없음): **SpringBoard 크래시 0** (5분), SpringBoard가 IOSurface 레이어 6개 생성, backboardd 스왑 진행. PosterBoard(배경화면)만 1회 크래시
- **Metal 프로브 부팅**: SpringBoard도 Metal 사용 (Siri UI: `SiriUICore.framework/SUICPipelineState.pipelinelib`, MPS 가우시안 블러). `MPSImageGaussianBlur initWithDevice:` → "Failed to get MPSDevice" → 프로브가 `supportsFamily:` Apple1–4/Common1–2, `supportsFeatureSet:` iOS 계열에 YES (A11처럼) → SpringBoard 크래시 0, MPS 계산 파이프라인 생성
- **backboardd의 실제 draw 트래픽 (sb-2, 5분)**: `setVertexBuffer:offset:atIndex:` 613, `setRenderPipelineState:` 473, **`drawIndexedPrimitives:…` 445**, `setFragmentBuffer:` 409, `setVertexBufferOffset:` 395, `setFragmentTexture:` 327, `setScissorRect:` 295, `setFragmentSamplerState:` 274, `endEncoding` 230, `setViewport:` 212, `setFragmentBufferOffset:` 100, **`drawPrimitives:…` 76**; 블릿 `copyFromTexture` 16, `generateMipmaps` 3
  - → G5에서 구현할 렌더 인코더 범위: 정점/조각 버퍼(+오프셋), 조각 텍스처/샘플러, 파이프라인, viewport/scissor, 인덱스/비인덱스 draw. 깊이/스텐실, 계산 인코더는 CA 기본 경로엔 거의 없음 (MPS/Siri 쪽은 계산 파이프라인 사용)

### 2026-11-22 — **POCO F5에 iOS 16.7.16 잠금화면 표시** ✅ (`build-local/logs/ui-1.log`)

- `make -C shim xnu-ui` (CoreAnimation 소프트웨어 렌더링, Metal 프로브 없음, `sweettouch=0 sweetkeys=0`) → 폰 화면에 **iOS 잠금화면** (사용자 육안 확인)
- 로그: SpringBoard/backboardd 크래시 없음, SpringBoard IOSurface 6개, `SWEET FB: display on → off → on` (backboardd RequestPowerChange), 1125x2436 논리 화면을 1080x2400 패널에 가운데 크롭, 10 Hz 갱신
- G0(소프트웨어 화면 기준선) 완료. 터치/버튼은 아직 꺼져 있음 (marble용 GT9916S SPI 터치·PMIC 키 드라이버 필요)


### 2026-11-22 — G4 1단계: CA 셰이더를 Adreno 725 기계어로 컴파일 ✅ (`build-local/g4/`)

- **AIR 읽기**: Homebrew/Ubuntu LLVM(23/18)의 `llvm-dis`가 iOS 16.7 AIR(`air64-apple-ios16.7.0`, metalfe-31001)를 그대로 읽음 → 후보 B(AIR → NIR 직접) 채택, SPIR-V 경유 안 함
- **pipelinelib 형식** (`tools/pipelinelib.py`):
  - `functions` = 함수당 metallib(MTLB) 451개; 표는 해시순, 항목 오프셋은 표 끝 기준
  - `pipelines.desc` 섹션 1 = 함수 이름 → 번호 (번호 = `functions` 안 **파일 순서**, 451/451 vert/frag 종류 일치로 확인)
  - 섹션 3 = 파이프라인 이름 → 번호; 섹션 7 = 파이프라인 레코드 (`com.apple.coreanimation.draw.<이름>` + vert/frag 함수 이름)
  - 레코드가 `default.metallib` 함수(예: `downsample_4_frag_lph`)를 이름으로 가리키기도 함 → 그 경우 `../default.metallib`(함수 141개)에서 찾음
  - CA가 요구한 21개 파이프라인 = 셰이더 16개 (`A2Xghfc` 계열 7개는 모두 같은 uber 셰이더 쌍 `VfxXgh` + `A2Xghfc`, 픽셀 형식만 다름)
- **컴파일러 `tools/air2ir3`** (Mesa ir3 위, 컨테이너 `marble-mesa`에서 `tools/air2ir3/build.sh`로 빌드):
  - LLVM 쪽: 내부 함수 alwaysinline → `always-inline, sroa, early-cse, instcombine, simplifycfg`
  - LLVM 블록마다 NIR 블록 하나 (unstructured, phi는 지역 변수) → `nir_lower_goto_ifs` → gallium freedreno와 같은 NIR 단계 (`ir3_nir_lower_io` → `ir3_finalize_nir` → variant)
  - AIR 인트린식: sample_texture_2d/3d(f16 결과 그대로 `sam (f16)`), convert, fmax/fmin/clamp/saturate/mix/dot/pow/exp/log/atan2/dfdx/dfdy/fwidth/fract/floor/sign/any/unpack, int min/max, get_width/height
  - 자원 배치:
    - Metal constant 버퍼 n → UBO n+1 (ir3가 상수 파일로 올림)
    - device 버퍼 n → 전역 주소, 주소는 UBO0[n]
    - 모듈 상수 → UBO15
    - 텍스처/샘플러 n → n; constexpr 샘플러 → 16+k (상태 값을 `.txt`에 기록)
    - **framebuffer fetch** (`[[color(n)]]` 입력, uber 셰이더가 사용) → ir3 bindless fb-read (gallium과 같은 set 4, slot 55+n)
  - varying은 이름(`generated(…)`)으로 VS 출력 ↔ FS 입력 연결 → `VAR0+i`, 목록은 `varyings.txt`
- **결과**:
  - CA 파이프라인 **21/21 컴파일**. 예: `Tds4` FS = `sam (f16)` 4회 + `mad.f16` 42명령, VS = 19명령
  - uber FS는 17,631명령 (152 KB), constlen 400 (config 버퍼로 분기하는 큰 셰이더)
  - `pipelines.desc` 전체 1,079개 파이프라인의 고유 셰이더 쌍 469개 중 **468개 컴파일**. 남은 1개 `inplace_copy_lph`는 `write_texture_2d`(이미지 저장) 사용
- **아직 확인 안 된 것**:
  - GPU에서 실행해 본 적 없음 → 정확성은 G5(런타임)에서 검증
  - `sample_texture_*`의 bool·float 인자 의미는 CA 사용형(offset 0, lod 모드 0/1)만 처리하고, 나머지는 실패시킴
  - 출력은 32비트로 넓혀 씀 (mediump 출력은 나중에)

### 2026-11-22 — G5-0: 첫 GPU draw (재생) ✅ (`build-local/logs/draw-1.log`)

- **방법**: 3D 상태 레지스터 수백 개를 손으로 맞추는 대신, 검증된 명령 스트림을 그대로 재생
  - Mesa freedreno(gallium)를 drm-shim(가짜 msm 커널) 위에서 `FD725`로 실행 → GLES2 프로그램 `tools/gpureplay/tri.c` (64x64 RGBA8: 빨강으로 지우고, 왼쪽 아래 절반에 초록 삼각형)
  - `FD_RD_DUMP=full`로 submit 1개(clear + draw, top-level IB 292 dwords) 캡처 (`FD_MESA_DEBUG=sysmem,noubwc,nolrz`)
  - drm-shim 패치(`tools/gpureplay/mesa-drm-shim.patch`): iova를 4 GiB 아래로 (우리 SMMU 컨텍스트가 32비트 VA), A725 항목(chip 0x07030002), highest bank bit 16 (kgsl gen7_4_0과 같게)
  - `rd2adt.py`가 버퍼 중 0이 아닌 4 KiB 페이지(12개, 49 KB)와 cmdstream 주소만 묶음 → ADT `/arm-io/marble-gpu` `replay` (`mkadt_marble.py --gpu-replay`)
- **커널** (`xnu/marble-patches/1020-marble-gpu-replay.patch`, `make -C shim xnu-gpudraw`):
  - SMMU 컨텍스트를 켜기 전에 캡처 iova 구간 0xff3ec000–0xfffff000 (12 MiB)을 연속 메모리 하나에 선형 매핑 (L1[3] 아래 테이블 8개)
  - CP bring-up과 zap이 끝난 뒤 링에서 `CP_INDIRECT_BUFFER` → `CP_WAIT_FOR_IDLE`
  - CPU에서 렌더 타깃 픽셀을 셈
- **결과 (첫 시도)**: 재생이 30 us 만에 끝남, SMMU 폴트 없음
  - 렌더 타깃 0xff3f4000: **초록 2016, 빨강 2080**, 그 밖 0
  - 2016 = 64x64에서 `x+y < 63`인 픽셀 수 → 삼각형이 정확히 그려짐
  - → Adreno 725의 3D 파이프라인 (VFD, VS/FS 실행, 래스터, RB 쓰기, 2D 블릿 clear)이 우리 커널에서 동작
- 다음: 이 재생 틀에 G4가 만든 CA 셰이더(`air2ir3` 출력)를 넣어 실행 → 그 뒤 G5 런타임(커맨드 스트림을 직접 생성)

### 2026-11-22 — G5-1: CoreAnimation 셰이더로 GPU에서 그리기 ✅ (`build-local/logs/draw-2..13.log`)

- **방법** (`tools/catest`): `air2nir`(G4 번역기를 라이브러리로 분리)의 NIR을 Mesa freedreno **gallium 드라이버에 직접** 넘김
  - `fd_drm_screen_create_renderonly` → `create_vs/fs_state(PIPE_SHADER_IR_NIR)`, UBO/텍스처/샘플러/정점 버퍼를 air2nir 자원 배치대로 바인딩 → `draw_vbo`
  - a7xx 상태 레지스터는 gallium이 생성. drm-shim + `FD_RD_DUMP`로 캡처 → `tools/gpureplay`로 폰에서 재생 → 픽셀 셈
- **결과** (64x64, 먼저 빨강으로 지움):

  | 시험 | 파이프라인 | 결과 |
  |---|---|---|
  | `blit` | `path_blit_vert_lph` + `attachment_clear_frag_lph` | 0인 32x32 사각형 1024 + 빨강 3072 ✅ |
  | `green` | `path_blit_vert_lph` + 손으로 쓴 AIR (half4(0,1,0,1)) | 초록 1024 + 빨강 3072 ✅ |
  | `tds4` | **`downsample_blur_vert_lph` + `downsample_4_frag_lph`** (CA 블러 다운샘플: 정점 속성, UBO 4개, 텍스처 4탭 f16, half 가중치, edr) | **초록 4096** ✅ |

- **잡은 문제들**:
  - FS UBO를 별도 `PIPE_BUFFER`로 만들면 그 BO가 submit 목록에 없어 rd 덤프에서 빠짐 → 재생 시 0. 사용자 상수 버퍼(스트림 BO)로 바꿈
  - 타일 텍스처는 업로드 blit이 따로 cmdstream을 만듦 → 시험은 LINEAR 텍스처(CPU 복사)로 단일 cmdstream
  - **`info.textures_used`/`samplers_used`가 비어 있어** ir3가 `SP_PS_CONFIG NTEX=0 NSAMP=0`을 냄 → 모든 샘플이 0. GLSL 프런트엔드는 sampler 변수에서 채우는데, 인덱스 방식인 air2nir는 직접 채워야 함 → 고침
  - 디버깅용: 재생 형식 v2 (`rd2adt.py … IOVA:SIZE`, 커널 패치 1024)로 텍스처·UBO·정점 버퍼 영역도 재생 후 확인. 비교 기준으로 Mesa GLSL 텍스처 삼각형(`tri.c -DTEXTURED`)도 재생 (2016 초록 ✅)
- 의미: AIR → NIR → ir3 컴파일 결과가 **실제 Adreno 725에서 맞게 실행됨**이 확인됨. 다음은 G5 본체: backboardd의 Metal 호출을 이 경로(gallium freedreno + 커널 제출)로 연결

## G5 런타임 계획 (2026-11-22)

G5-1로 AIR→NIR→ir3 결과가 GPU에서 맞게 도는 것을 확인했으니, 이제 backboardd의 Metal 호출을 실제 GPU로 보내는 런타임을 만든다. 핵심 결정: **명령 스트림 생성은 Mesa freedreno(gallium)를 그대로 iOS 사용자 공간에서 돌린다** (a7xx 상태 레지스터를 직접 쓰지 않음).

| 단계 | 내용 | 완료 기준 |
|---|---|---|
| **R1 커널 GPU 서비스** | `marble_gpu.c`: GPU BO 할당(연속 메모리, GPU VA 매핑, 고정 VA 가능), IB 제출(링에 `CP_INDIRECT_BUFFER` + 펜스 쓰기), 펜스 대기. `MarbleAccelerator` 사용자 클라이언트(타입 `'marb'`)로 노출, BO는 `clientMemoryForType`로 사용자 매핑 | 폰의 사용자 공간 도구(`gpusubmit`)가 캡처한 Tds4 draw를 이 인터페이스로 제출해 같은 픽셀을 얻음 |
| **R2 Mesa on iOS** | Mesa(gallium freedreno + ir3 + nir + util)를 iOS arm64로 교차 빌드. `src/freedreno/drm`에 `marble` 백엔드(fd_device/bo/submit → R1 사용자 클라이언트) | 폰에서 catest가 직접 그림 |
| **R3 MarbleMetal** | 프로브 번들을 실제 구현으로: MTLDevice/큐/커맨드 버퍼/렌더 인코더/블릿 → gallium. CA 셰이더는 호스트에서 `air2nir` 후 **직렬화한 NIR**로 번들에 넣음(기기에 LLVM 불필요, ir3 컴파일만 기기에서). 텍스처는 IOSurface 메모리를 GPU에 매핑 | backboardd가 프로브 대신 실제 장치로 한 프레임 그림 |
| **R4 CA 합성** | SpringBoard 잠금화면을 GPU로 합성, 소프트웨어 대비 측정 | 잠금화면이 GPU 경로로 표시 |

### 2026-11-22 — G5 R1: 사용자 공간에서 GPU 제출 ✅ (`build-local/logs/gpusvc-5.log`)

- 커널 (`xnu/marble-patches/1025-marble-gpu-service.patch`, boot-arg `marblegpu=2`):
  - BO: 연속 메모리, GPU VA 매핑 (자동 0x80000000부터 또는 고정 주소), 자체 페이지 테이블 풀, CB0/CB1 TLBIALL
  - 제출: IB마다 `CP_INDIRECT_BUFFER` → `CP_WAIT_FOR_IDLE` → 펜스 워드에 `CP_MEM_WRITE`
  - 대기: 펜스 폴링
- `MarbleAccelerator` 사용자 클라이언트 `'marb'`: 0 info, 1 bo_new, 2 submit, 3 wait, 4 log. BO는 `IOConnectMapMemory64`로 매핑
- 시험: msh에서는 동적 실행 파일이 dyld 단계에서 SIGKILL됨 (Apple `hidutil`도 같음) → launchd 부팅(`make -C shim xnu-gpusvc`)에서 backboardd가 MarbleMetal 번들을 로드할 때 `gpusubmit_run()`이 번들 안 캡처(`gpu.mrpl` = CA Tds4)를 제출
- 결과: **backboardd·SpringBoard 각각 Tds4 draw 제출 → 펜스 완료, 렌더 타깃 초록 4096**
- 잡은 문제: `clientMemoryForType`의 write-combine 요청이 적용되지 않아 사용자 매핑이 캐시 가능 → GPU가 IB를 못 읽고 멈춤. 제출/대기 때 커널 별칭으로 BO를 clean+invalidate (데이터 캐시가 물리 태그라 됨). 나중에 매핑 캐시 속성을 제대로 맞출 것
- 남은 것: BO 해제 없음(최대 256개), 자체 시험이 번들을 로드하는 모든 프로세스에서 돎 → R2에서 정리

### 2026-11-22 — G5 R2: 기기 안에서 Mesa freedreno로 그리기 ✅ (`build-local/logs/gpumesa-5.log`)

- **iOS 교차 빌드** (`tools/mesa-ios/setup.sh`, Mesa 패치 `tools/mesa-ios/mesa-ios.patch`):
  - meson 교차 파일(Xcode iphoneos clang, arm64, iOS 16)
  - bison/flex는 컨테이너 것을 쓰는 래퍼 (`tools/mesa-ios/bin`, macOS bison 2.3은 너무 오래됨)
  - libdrm은 헤더만
  - Mesa 수정 3곳:
    - Darwin도 `with_gfx_compute` (아니면 libnir가 빈 스텁)
    - freedreno `drm` 하위 디렉터리를 Darwin에서도 빌드
    - `fd_bo_map_os_mmap` → `marbledrm_mmap`
- **`marbledrm.c`**: Mesa msm 백엔드가 부르는 libdrm·msm uAPI를 `'marb'` 사용자 클라이언트 위에 구현
  - msm 1.4로 보고 (softpin, submit queue, GMEM base; syncobj/fence fd 없음)
  - 구현한 명령: GEM_NEW / INFO(IOVA, offset) / SUBMIT(IB 목록) / WAIT_FENCE / CPU_PREP / GET_PARAM(chip 0x07030002, hbb 16 …)
  - 스레드 잠금 있음
  - renderonly 스텁
- **기기 안 시험**: catest를 `-DCATEST_IOS`로 MarbleMetal 번들에 링크 (번들 6.9 MB)
  - CA Tds4 NIR은 호스트에서 `air2nir` 후 `nir_serialize`한 것 (`CATEST_SAVE`)
  - 기기에서 deserialize → ir3 컴파일 → gallium draw → `texture_map`으로 회수
- **결과**: backboardd와 SpringBoard에서 각각 **`catest: tds4 done: 4096 green`**, 크래시 없음
- 잡은 문제:
  - 고친 `freedreno_bo.c`가 다시 빌드되지 않아 `/dev/null`을 mmap → NULL → `fd_pipe_new2` SEGV. atos로 찾고 강제 재빌드로 해결
  - gallium이 여러 스레드에서 GEM_NEW → 핸들 중복 → GPU 멈춤 → marbledrm에 mutex
  - 커널이 wait 중에 잠금을 쥐고 있어 다른 스레드의 submit이 막힘 → wait는 잠금 밖에서 (패치 1026)
- 다음: **R3** — 프로브 대신 MarbleMetal이 실제 MTLDevice를 gallium 위에 구현

### 2026-11-22 — G5 R3 계획과 R3a: 사용자 메모리를 GPU로 (`build-local/logs/gpuimport-1.log`)

R3(실제 MTLDevice)를 네 단계로 나눔:

| 단계 | 내용 |
|---|---|
| **R3a** ✅ | 작업(task) 메모리(IOSurface·malloc)를 GPU에 매핑. 커널 `'marb'` 선택자 5 (IOMemoryDescriptor로 wire → 커널 매핑 → 페이지 단위 GPU VA, 패치 1027), marbledrm이 dma-buf 토큰으로 노출 → gallium `resource_from_handle(FD)` (Mesa는 `lseek` 대신 `marbledrm_import_size`) |
| R3b | MarbleMetal 객체를 gallium 위로: MTLBuffer/MTLTexture (IOSurface는 R3a 경로), 큐/커맨드 버퍼(완료 핸들러 스레드), 샘플러/depth-stencil. `pipelines.desc` 파이프라인 레코드의 정점 디스크립터·색 형식·블렌드를 파싱하고, 21개 파이프라인의 NIR을 호스트에서 만들어 번들에 넣음 |
| R3c | 렌더 인코더(viewport/scissor/버퍼/텍스처/샘플러/draw, 색 첨부 load/store) → gallium, 블릿(copy, mipmap) → `resource_copy_region`/`blit` |
| R3d | backboardd가 잠금화면 프레임을 GPU로 합성 |

- R3a 결과: 기기에서 `tds4i`가 `posix_memalign`으로 잡은 메모리(0x5a로 채움)를 렌더 타깃으로 가져와 그림 → **CPU가 그 메모리를 직접 읽어 초록 4096**. backboardd·SpringBoard 모두 같음

### 2026-11-22 — G5 R3b-1: CA 파이프라인 팩을 기기에서 컴파일 ✅ (`build-local/logs/gpupack-2.log`)

- **파이프라인 레코드 해석**: `tools/pipelinelib.py state` — `pipelines.desc` 섹션 7의 정점 속성(index, format, offset, buffer), 레이아웃(stride, step function), 색 첨부(형식, 블렌드 인자·연산, write mask)
- **팩 생성**: `tools/capack.py` → `build-local/g4/capack/`
  - 21개 파이프라인, 고유 vs/fs 쌍 12개, NIR 직렬화 약 400 KB
  - `pipelines.json`: 파이프라인별 쌍 번호, 바인딩(UBO·장치 버퍼·텍스처·샘플러·constexpr 샘플러), varying, 정점 디스크립터, 색 상태
  - `air2ir3`가 `vs.nir`/`fs.nir`와 `bind.json`을 씀
- **기기 쪽**: `tools/mesa-ios/marble/mgpu.c` — 프로세스당 freedreno 화면·컨텍스트 하나(`mg_open`), 팩 NIR → deserialize → driver_location 지정 → `finalize_nir` → `create_vs/fs_state`(`mg_shader`)
- **결과**: backboardd에서 **`CA pack: 21/21 pipelines have shaders`**, 크래시 없음
  - 첫 쌍(uber 셰이더 `P0081Xm_A2Xghfc`) 7.7 s, 나머지 쌍 2–16 ms
  - 7.7 s는 대부분 첫 ir3 초기화·uber 셰이더 크기 → 나중에 디스크 캐시 또는 호스트 미리 컴파일 검토
- 잡은 문제: `lg()`는 printf 형식인데 `%@`(NSNumber)를 넘겨 SIGSEGV → `%d`
- 아직: shaderdb 통계가 디버그 콜백으로 안 옴(비동기 컴파일 큐 추정)
- 다음: **R3b-2** — MTLBuffer/MTLTexture/큐/커맨드 버퍼를 gallium 위에, 이름으로 팩 파이프라인 찾기

### 2026-11-22 — G5 R3b-2: MarbleMetal 객체를 gallium 위로 (`build-local/logs/gpuobj-1.log`)

- `userland/marblemetal/MarbleGallium.m` (MarbleMetal.m이 `MARBLE_MESA`일 때 include), `mgpu.c`에 자원·샘플러·fence API
  - **MTLBuffer**: 페이지 정렬 task 메모리를 R3a 경로로 GPU에 import. `-contents`는 CPU 메모리, `-gpuAddress`는 GPU VA. NoCopy는 호출자 페이지를 그대로 import
  - **MTLTexture**: 디스크립터 → gallium 텍스처(타일). IOSurface 평면과 `newLinearTextureWithDescriptor`(버퍼 위 텍스처)는 선형 메모리 import. `replaceRegion` → `texture_subdata`
  - **MTLSamplerState** → gallium 샘플러 CSO
  - **큐/커맨드 버퍼**: commit = gallium flush + fence → scheduled 핸들러, 직렬 큐가 fence를 기다린 뒤 completed 핸들러
  - **함수/파이프라인**: `newFunctionWithDescriptor`가 이름을 기억. `newRenderPipelineStateWithDescriptor`가 label, 아니면 (vertex, fragment) 이름으로 팩을 찾음. 팩 셰이더는 쌍마다 한 번 컴파일해 공유(부팅 때 미리)
  - 인코더는 아직 프로브(R3c)
- **기기 결과**: 크래시 없음. backboardd 첫 커맨드 버퍼 commit까지 진행(로그 창 300 s에서 끝남)
- **알게 된 것**:
  - CA는 파이프라인을 두 경로로 만듦
    - pipelinelib 이름(PBGRA…, 팩 21개)
    - 디스크립터 + `default.metallib`의 범용 함수(`fixed_vert_lph_spc` + `fixed_frag_lph_cpf`, function constant로 특수화; label `com.apple.coreanimation.draw.Pw30rBsov_TcimXhfcx_Igrn` 등)
    - 팩에서 찾은 건 블러 3개(`downsample_4/8`, `narrow_blur_19`)뿐
  - 화면 경로는 **XR 형식**
    - 554 `BGR10_XR`, 550(SDK에 없는 비공개 형식, label의 `b3a8`)
    - 둘 다 아직 gallium 형식 없음
  - 커널 GPU 메모리 관리가 부족
    - 페이지 테이블 풀 64장(최대 128 MiB)
    - VA는 bump 할당이고 해제 없음
    - → import `kIOReturnNoMemory`(0xe00002bd)
  - 일부 import `kIOReturnVMError`(0xe00002c8): 읽기 전용 페이지를 `kIODirectionInOut`으로 prepare한 것으로 추정
- 다음:
  - **R3b-3** 커널 BO 해제·VA 재사용·큰 테이블 풀, 읽기 전용 import
  - 디스크립터 파이프라인(function constant 특수화)을 기기에서 air2nir로 컴파일, 또는 팩을 label 기준으로 확장
  - XR 형식 결정

### 2026-11-22 — G5 R3b-3: 해제되는 GPU 버퍼 ✅ (`build-local/logs/gpufree-3.log`)

- 커널 패치 1028:
  - GPU VA를 64 KiB 단위 first-fit으로 할당하고 해제함. 2–3 GiB 전체에 쓸 페이지 테이블(L2 + L3 512장)을 미리 확보
  - BO 슬롯 4096개를 재사용. 메모리는 `kmem_alloc`(비연속), 소유자 검사
  - 선택자 6으로 BO 해제, `clientClose` 때 그 클라이언트의 BO 모두 해제
  - 읽기 전용 import 허용, 해제 때 wiring 반환
  - 캐시 flush는 CPU가 매핑했거나 import한 BO만
- marbledrm: GEM 핸들 재사용, `GEM_CLOSE` → 커널 해제
- MarbleMetal: 프로브 로그는 클래스/선택자당 처음 3번만 (로그가 1 MB에서 잘려 첫 프레임 뒤가 안 보였음)
- 결과:
  - import 실패와 `kIOReturnNoMemory` 사라짐, 패닉 없음
  - tds4 4096 초록
  - backboardd가 로그 끝까지 계속 동작, BO 최대 256개(약 60 MB)에서 유지
- 남은 것:
  - `newLinearTextureWithDescriptor`의 offset 0x100(페이지 정렬 아님) → winsys offset 필요
  - XR 형식 550/554, 형식 23(R16Uint), 43(BGR5A1)

### 2026-11-23 — G5 R3c-1: 렌더 인코더를 gallium으로 (`build-local/logs/gpuenc-2.log`)

- `tools/mesa-ios/marble/mgdraw.c` + `mgpu.h`(C와 ObjC가 같이 씀):
  - 렌더 패스: 프레임버퍼, 시작할 때 clear
  - 파이프라인: 디스크립터의 블렌드와 정점 요소
  - 뷰포트(Metal y 뒤집기, depth 0..1), scissor, 컬링
  - 바인딩: 상수 버퍼 UBO n+1, device 버퍼 주소 UBO0, 모듈 상수 UBO15, 텍스처, 샘플러, constexpr 샘플러는 16+k(지금은 기본 linear)
  - 인덱스 그리기, CPU 메모리 정점/인덱스
- `MarbleRenderEncoder`(MarbleGallium.m): CA가 부르는 set*/draw* 메서드 구현. 정점 셰이더 입력 순서 = Metal 속성 인덱스(mg_shader가 같이 돌려줌)
- 잡은 문제: 정점 속성 인덱스는 0–30 → 31을 읽어 Metal assert로 backboardd SIGABRT 반복
- 결과: 크래시 없음. backboardd 256 패스, 그리기 0, 건너뜀 627
  - 613번: 파이프라인 없음. 디스크립터 파이프라인(`fixed_vert_lph_spc` + `fixed_frag_lph_cpf`, function constant 특수화)이 팩에 없음
  - 14번: 대상 텍스처 없음. 형식 550
- 형식 550 = IOSurface `'b3a8'`
  - 2평면: BGR10(XR) 32비트 + A8. 1125x2436, 13.9 MB
  - 평면 0의 base/stride가 0으로 나와 import 못 함
- 다음:
  - 디스크립터 파이프라인: function constant 값을 기기에서 받아 호스트에서 특수화(또는 기기 air2nir)
  - `b3a8`/`w30r`(554) 형식

### 2026-11-23 — G5 R3c-2: CA 디스크립터 파이프라인 = pipelinelib 변형 (`build-local/logs/gpuenc-3.log`)

- CA의 디스크립터 label `com.apple.coreanimation.draw.<key>`는 pipelinelib 변형 이름에서 `Xm`(첫 `_` 앞)과 `A2`(`Xh` 앞)만 뺀 것
  - 예: `Pw30rBsov_TcimXhfcx_Isrc` = `Pw30rBsovXm_TcimA2Xhfcx_Isrc`
  - 형식 접두사(`Pb3a8`/`Pw30r`)까지 같은 변형이 이미 특수화되어 있음
  - → function constant 특수화가 필요 없음
- `tools/capack.py`:
  - 대상: 기본 21개 + `Pb3a8`/`Pw30r`/`PBGRA` 변형 전부. 786 파이프라인, 셰이더 쌍 442개, 5.4 MB
  - 항목마다 `key`(label 형태)와 `warm`(부팅 때 미리 컴파일)
  - air2ir3가 실패한 쌍은 건너뜀: `Tipc`, 텍스처 쓰기 1개
- 기기:
  - label key로 찾음
  - pipeline library의 `newRenderPipelineStateWithName:`도 실제 파이프라인(팩의 정점/색 상태)
  - 나머지는 처음 쓸 때 컴파일
- 결과(backboardd 256 패스):
  - 건너뜀 615
    - 파이프라인 없음 106 (전에는 613)
    - 대상 없음 509
  - 이름 조회 46/57, label 조회 29/35 찾음
  - 못 찾은 것: `TcmaLln`/`Tc4p`/`Bdso` label, `P0551` 이름, `Tipc`
- 다음: 그리기 대상 형식 `b3a8`(550)/`w30r`(554)

### 2026-11-23 — G5 R3c-3: CA가 GPU로 그림 ✅ (`build-local/logs/gpusrgb-8.log`)

- **형식**:
  - D22 ADT `/product` `artwork-display-gamut`이 `P3`라서, Metal 장치가 있으면 CA가 XR 형식(`b3a8`/`w30r`)을 씀
  - `tools/mkadt_marble.py`가 이를 `sRGB`로 바꿈 → CA가 BGRA8 표면과 `PBGRA` 파이프라인을 씀
  - 패널도 8비트 BGRA이고, 프레임버퍼의 CPU 복사도 BGRA만 처리함
- **크래시 1**: backboardd가 두 번째 그리기에서 SIGSEGV(`fd6_emit_3d_state`, `ctx->batch` 쓰레기)
  - 원인: a6xx 텍스처 상태 키가 샘플러 16개(`fd6_texture_key.samp_seqno[16]`)인데, constexpr 샘플러를 16+k에 두어 32개를 바인딩 → 스택 넘침
  - 고침: air2nir `CONSTEXPR_SAMPLER0` = 12. CA 셰이더는 인자 샘플러 ≤ 2, constexpr ≤ 3. 기기는 16개만 바인딩
- **고친 것 2**: fence가 batch를 가리키면, 기다리는 쪽(완료 스레드)이 잠금 없이 flush함 → commit 때 잠금 안에서 `fence_finish(…, 0)`
- **빌드 함정**: 번들 Makefile이 Mesa 라이브러리에 의존하지 않아 재링크가 안 됐음 → 의존성 추가
- **결과**: backboardd 222 패스, **그리기 451번 GPU 실행**
  - 건너뜀 97: 파이프라인 없음
  - 크래시, fence 타임아웃 없음
  - 화면 스왑은 BGRA IOSurface
- 첫 화면 사진(사용자): 잠금화면 배치(시계, 손전등/카메라 버튼, 홈 막대)는 맞음. 글자는 꽉 찬 사각형
  - 원인: CA의 글리프 아틀라스(A8)가 버퍼 +0x100에 있어 페이지 정렬이 아님 → GPU에 안 붙었음
  - 고침: 그 주소가 든 페이지부터 import하고 winsys handle `offset`을 씀. freedreno a6xx는 offset을 레이아웃에 반영함
- 두 번째 사진: 시계 "4:02" 글자 모양이 나옴
  - 남은 깨짐: 시계가 여러 곳에 선명하게 복사됨, 글자 윗부분이 줄무늬
  - 배경 블러(`Tds4`/`Tds8`/`Tn*`)의 오프셋/가중치 문제로 추정했으나 틀림 → R3c-5

### 2026-11-23 — G5 R3c-5: 렌더 타깃 덤프, framebuffer fetch 두 버그 ✅ (`build-local/logs/gpudump-barrier.log`)
- **덤프 도구**: 번들을 `make -C userland/marblemetal EXTRA_CFLAGS=-DMARBLE_DUMP=N`으로 빌드
  - 모든 패스에 `PASS`/`PASSD` 줄, 패스 N부터 N+40까지 draw마다 `DRAW`/`DRAWV`/`DRAWT` 줄(파이프라인, 뷰포트, 시저, FS 텍스처)
  - 패스 N부터 렌더 타깃과 FS 입력 텍스처를 RGBA8로 점 샘플링(긴 변 ≤ 192) → zlib + base64, 최대 64장
  - `tools/mmtldump.py LOG OUTDIR` → PNG + `passes.txt`
  - USB 로그는 stderr를 약 256바이트 조각으로 보내고 조각 사이 바이트를 잃음 → 한 줄 180자 + CRC
  - 덤프 중 화면 갱신이 늦어져 backboardd가 워치독 SIGKILL을 한 번 받음(진단 빌드만)
  - 그 밖의 진단 빌드 플래그: `MARBLE_SKIP_BLUR`(블러 draw 생략), `MARBLE_SYSMEM`(`FD_MESA_DEBUG=sysmem`)
- **버그 1: 시계가 여러 곳에 복사됨**
  - 블러를 끄면 시계가 통째로 사라짐: iOS 16 잠금화면 시계는 블러 배경을 글자 마스크로 찍는 vibrancy 재질
  - 덤프: 시계 레이어(765x415)는 정상. 복사본은 `Pw30rXm_TlubA2Xhf_Isrc` draw 직후 생김(약 455px 간격)
  - 이 셰이더는 framebuffer fetch(`[[color(0)]]`)를 씀. GMEM 타일 모드에서 엉뚱한 bin을 읽음. `FD_MESA_DEBUG=sysmem`이면 정상
  - 우회: `mesa-ios.patch`에 `fd_batch::fbfetch` 추가. 화면을 읽는 draw가 있는 배치는 sysmem으로 그림. GMEM 쪽 근본 원인은 아직 모름
- **버그 2: 시계 레이어가 대각선으로 잘림**(사진: "Wedn…", "4:3…"에서 오른쪽 위 삼각형이 없음)
  - 덤프로 거슬러 올라감: 축소 패스(101x67)의 `Tc3bA2Xhf_Idst`(framebuffer fetch, 시저 2,2) 결과부터 왼쪽 아래 삼각형만 있음
  - 정점/인덱스(CPU 값, 새 버퍼로 복사해도 같음), 정점 속성 매핑, ir3 preamble(`IR3_SHADER_DEBUG=nopreamble`)은 원인 아님
  - 원인: 앞 draw의 결과가 색 캐시(CCU)에 남아 있어, 쿼드의 첫 삼각형이 framebuffer fetch로 옛 메모리를 읽음
  - 고침: `mg_draw`가 framebuffer fetch 셰이더(`mg_shader_obj.fbfetch`) 앞에서 `texture_barrier(PIPE_TEXTURE_BARRIER_FRAMEBUFFER)`
- **결과**: 잠금화면 정상. 날짜("Wednesday, December 31"), 시계, 배터리, 카메라 버튼, 홈 막대
  - backboardd 크래시 없음. 그리기 245번, 건너뜀 34번(전부 파이프라인 없음)
  - 화면 왼쪽의 `exec …` 글자는 커널 콘솔이 프레임버퍼에 찍은 것(GPU 문제 아님)
  - 손전등 버튼이 안 보임. 빠진 파이프라인(`TcmaLln`, `Tc4p`, `TcimBdso`, `Tmap`) 중 하나로 추정, 확인 안 함
- **남은 것**: constexpr 샘플러 해석. GMEM framebuffer fetch: barrier만으로는 안 고쳐짐(R3c-6 뒤 시험, `build-local/logs/gpugmem-1.log`: Tlub draw 뒤 복사본 다시 생김) → sysmem 우회 유지, 근본 원인은 아직 모름

### 2026-11-23 — G5 R3c-6: CA 우버 셰이더 변형 = 함수 상수 특수화 ✅ (`build-local/logs/gpuuber-3.log`)
- 빠진 파이프라인 6개(`PBGRA{,Bsov,Bdot}_TcmaLlnXhf`, `PBGRA_Tc4pXhf_Isrc`, `PBGRA_TcimBdsoXhf_Icir`, `PBGRA_TmapXhf_Idst_Isr1Clm`)는 pipelinelib에 미리 컴파일된 변형이 없음
  - CA가 런타임에 우버 셰이더 `fixed_vert_lph_spc` + `fixed_frag_lph_cph`(QuartzCore `default.metallib`, `ogl_metal_uber.metal`)를 `MTLFunctionConstantValues`로 특수화해서 만듦
- **기기**: `-newFunctionWithDescriptor:`가 `fixed_*` 함수의 상수를 받아 둠
  - getter가 없어서 `-description`("name: X; type: T; value: (v)")을 파싱함
  - 팩에 없는 파이프라인이면 `UBER <label> V|F <offset> name=v ..`를 100자 조각으로 로그에 남김
  - 160자 조각은 USB 로그의 256바이트 경계에서 바이트를 잃었음
- **호스트** `tools/cauber.py PACKDIR LOG..`: 조각을 다시 맞춰서 검증함(조각 길이, `fc_name=int` 형식, 줄바꿈이 빠져 붙은 줄도 분리)
  - air2ir3를 `AIR2NIR_FC=constants.fc`로 실행 → 팩에 `<label key>` 이름으로 추가(`constants` 필드 포함)
  - capack.py를 다시 돌리면 그 뒤에 다시 실행해야 함
- **air2nir 함수 상수**:
  - `@_Z<n><name>.MTL_FC_INIT_<i>_<t>` 전역에 값을 넣음. CA가 안 준 상수는 0
  - `air.is_function_constant_defined`는 상수로 접음
  - `air.normalize_function_constant_predicate(x)`는 `x != 0`으로 바꿈. 이게 남아 있으면 globalopt가 static initializer를 평가하지 못함
  - 그 뒤 `globalopt,ipsccp,instcombine,simplifycfg` → `__metal_implicit_fc_pred_N`이 상수가 됨
  - 술어가 0인 인자와 출력(`air.function_constant` 메타데이터)은 건너뜀
  - `air.get_null_texture_*`는 묶이지 않은 텍스처로 처리: 샘플하면 0
  - 디버그: `AIR2NIR_FC_DUMP=prefix`로 특수화한 모듈을 `.ll`로 덤프
- 우버 변형은 함수 쌍이 같아서 함수 쌍 대체 조회(`pack_by_functions`)에서는 뺌. 라벨로만 찾음
- **결과**: backboardd 그리기 620번, **건너뜀 0**, 크래시 없음

### 2026-11-23 — G5 R3c-7: 홈 화면이 GPU로 그려짐 ✅ (`build-local/logs/gpuhome-2.log`)
- **잠금 해제**: 터치는 아직 안 됨(SE4 SPI는 GPI DMA 필요, shim-design.md). 대신 이미 있던 부팅 옵션 `sweethidtest=40`을 씀
  - 40초마다 Home(Menu) 키를 누름. 두 번째 누름에서 홈 화면이 열림
  - 빌드: `make -C shim xnu-gpusvc XNU_CMDLINE="<기본값> sweethidtest=40"`
- 홈 화면에서 새로 나온 우버 변형 4개를 `cauber.py`로 추가해서 모두 10개: `PBGRA_TimgBdsoXhfn_Isrc`, `PL555_TimgXhfn_Isrc`, `PL555_Xhf`, `PBGRABadd_TimgXhf_Ialp`
- 포맷 추가:
  - 43 BGR5A1 → `B5G5R5A1_UNORM`. 아이콘이 쓰는 CA의 L555 타깃. 사진상 색이 맞아서 비트 순서 추정이 확인됨
  - 23 R16Uint
- **결과**: backboardd 그리기 1901번, 건너뜀 0, 크래시 없음
  - 사진: 상태바, 아이콘(Photos, App Store, Settings), 독(Phone, Safari, Messages, 알림 배지), Search 알약 모두 정상
- **남은 것**:
  - 화면 위쪽의 흰 사각형 2개(위젯 자리로 보임). 미지원 포맷 542(465x465)일 가능성 있음, 확인 안 함
  - "Waiting..." 아이콘은 설치 대기 앱으로 GPU 문제는 아님
  - 터치

### 2026-11-23 — G5 R3c-8 조사: 홈 화면 위쪽 흰 사각형 = 작은 위젯 (`build-local/logs/gpurb4-1.log`)
- 465×465 = 작은 위젯(155 pt @3x) 2개. backboardd가 받는 IOSurface `'_RB4'`, MTLPixelFormat **542**
  - 이 surface를 만드는 Metal 클라이언트는 로그에 없음(다른 프로세스가 만들어 넘김)
- 평면 구성(덤프 추가): plane 0 = 465×465 1바이트(행 간격 512), plane 1 = 465×465 2바이트(오프셋 0x3a200). 압축 타입 0
  - 8비트 평면 + 16비트 평면이 둘 다 full-res → YCbCr 4:4:4 2평면으로 보임(추정)
  - `bytesPerRow`는 0으로 나옴 → 지금 경로는 "linear plane 없음"으로 건너뜀
- 같이 빠진 것: `Tipc` 파이프라인(`PBGRA/Pb3a8/Pw30rXm_TipcA2Xhf_Isrc`). air2ir3가 텍스처 쓰기에서 실패해 팩에 없음
- 고치려면: 2평면 텍스처(평면별 view) + `Tipc` 셰이더 번역(air.write_texture 지원). 아직 안 함

### 2026-11-23 — G5 R3c-9: 설정 앱이 GPU로 그려짐, 글자 텍스처 import 수정 ✅ (`build-local/logs/gpuapp-6..7.log`)
- 터치로 설정 앱을 열어 봄: 화면 구성, 아이콘, 토글은 정상. 메뉴 이름이 검은 막대이거나 비어 있었음
- 원인: 메뉴 이름 글자는 A8 텍스처. CA가 꽉 맞춘 버퍼(16–64 KiB)의 **+0x100**에 둠
  - fd6 `layout_resource_for_handle`은 `layout.size`(오프셋 + 4 KiB로 올린 slice 크기)가 BO보다 크면 거부함
  - 그래서 버퍼 바로 뒤 페이지가 매핑돼 있는지에 따라 됐다 안 됐다 했음(`kIOReturnVMError`)
- 고침: `mesa-ios.patch`에서 선형 단일 레벨/레이어 텍스처는 `오프셋 + pitch×(h−1) + 행 길이`만 BO 안에 들어가면 받아들이게 함
  - `mg_texture_import`는 실제 쓰는 길이로만 붙임. 4 KiB 패딩을 더해 붙이면 잠금화면 아틀라스가 매핑 안 된 페이지에 걸려 실패했음
- 설정 앱에서 새로 나온 우버 변형 2개(`PBGRABsov_TmuaXhf_IsrcCcl_Isrg`, `PBGRABadd_TcimXhf_Ialp`)를 `cauber.py`로 추가. 모두 12개
- **결과**: 메뉴 이름이 스크롤해도 모두 정상(사용자 확인). 그리기 16150번까지 건너뜀 0
- Wi-Fi 줄 오른쪽 값(검은 사각형이던 것)도 같은 빌드에서 정상(사용자 확인)
- 남은 것: 작은 위젯(포맷 542, `Tipc`)

### 2026-11-23 — G5 R3d: 프레임 시간 (`build-local/logs/gpuperf-9.log`, 패치 1031)
- 사용자 피드백: 스크롤이 버벅이고, 커널 콘솔 글자가 화면을 덮음
- **화면 쪽**:
  - `sweetfb_hz`가 기본 10(초당 10번 패널 복사)이었음 → 60으로
  - 패널 복사(CPU memcpy, 약 10 MB)는 평균 1.9 ms, 최대 4.3 ms → 병목 아님
  - `sweetfb_noconsole=1`: 첫 프레임 이후 콘솔이 화면에 안 그려짐
  - 둘 다 shim 기본 커맨드라인에 넣음
- **측정 추가**:
  - 명령 버퍼마다 encode(생성→commit) / flush / gpu(완료까지) 시간
  - mgpu 호출별 시간, `mg_draw` 구간별 시간, 커널 submit 횟수와 시간
  - 2초마다 `MarbleMetal: ...` 로그
- **고친 것**:
  1. 커널이 submit마다, 그리고 wait 뒤마다 CPU쪽 BO 전체(100 MB 이상)의 캐시를 비웠음
     - 이제 submit은 BO 목록에 있는 것만 비움(marbledrm이 목록을 넘김)
     - CPU가 GPU 결과를 읽을 때는 `CPU_PREP`에서 그 BO 하나만(selector 7), 화면 복사는 읽는 줄만 비움
     - gpu 단계 9 ms → 1 ms. 예전 동작은 `marblegpuflush=1`
  2. `mg_draw`가 매 draw마다 모든 상태를 다시 묶었음 → 바뀐 것만 묶음. 효과는 작았음
- **남은 병목**: draw 시간 대부분이 freedreno `draw_vbo` 안의 **커널 submit**
  - CA가 오프스크린 결과를 다음 패스에서 읽을 때마다 배치를 바로 제출함
  - 스크롤 중 2초에 submit 약 680번, 한 번에 약 1.8 ms
- **submit 합치기 시도**: `no_implicit_sync` + `should_defer`의 BO 한도 30 → 1024(`mesa-ios.patch`), IB 한도 256
  - draw 0.35 → 0.06 ms, submit 214 → 40/2초로 빨라짐
  - 그러나 **GPU 행**: `wait 681 timed out`, rbbm busy, rptr 멈춤 (`gpuperf-merge-hang.log`) → 글리치
  - 지금은 `MG_MERGE_SUBMITS=1`일 때만 켜짐
- **결과**: 글리치 없음, 조금 부드러워짐(사용자 확인)
- 다음:
  - submit 하나의 비용 1.8 ms 줄이기(큰 렌더 타깃 BO의 캐시 청소가 유력)
  - 합친 submit이 a7xx를 멈추게 하는 원인 찾기
- **합치기 2차 시도** (패치 1032, `gpuperf-merge-wfi.log`): 커널이 한 submit 안의 IB 사이마다 `CP_WAIT_FOR_IDLE`
  - GPU 행은 사라짐. 명령 버퍼 처리량은 2–3배(37–52/s)
  - 그러나 화면이 멈칫하고 깜빡임(사용자 확인). 타임아웃은 없음 → 동기화/순서 문제로 추정. CPU나 화면 복사가 GPU가 끝나기 전 버퍼를 읽는 것 등. 확인 안 함
  - 합치기는 계속 `MG_MERGE_SUBMITS=1`일 때만. 진단 빌드: `EXTRA_CFLAGS=-DMARBLE_MERGE`
- **합치기 3차 시도**: 커널 지연 해제(아래)를 넣고도 깜빡임과 멈칫거림이 더 심해짐(사용자) → 합치기는 접음
- **submit 비용 측정** (패치 1033, `gpusubmit-cost.log`): 스크롤 중 submit 한 번에 링 대기 1 µs, 나머지 4 µs, **캐시 청소 1.4–1.7 ms(약 21 MB)**
  - 21 MB는 CA의 전체 화면 렌더 타깃 2개(1125×2436×4 ≈ 11 MB씩)
- **청소 건너뛰기 시도** (`gpusubmit-skipclean.log`): GPU가 마지막으로 쓴 imported BO는 CPU_PREP 전까지 청소 안 함
  - 청소 0.3–0.9 ms(12.6 MB), 명령 버퍼 최대 53/s(이전 15–18)
  - Mesa 자체 BO에도 적용하면 부팅 중 CP 행 → imported 메모리로만 제한
  - 그래도 **심하게 깜빡이고 깨짐**(사용자 영상). CPU가 CPU_PREP 없이 그 surface에 쓰는 경로가 있음(다른 프로세스, CA 자체로 추정)
  - → `marblegpuflush=3`일 때만. 기본은 목록의 BO 전부 청소
- **커널 지연 해제**: Mesa는 마지막 submit을 큐에 넣자마자 BO를 닫음. 지금은 그 submit의 fence가 지날 때까지 매핑을 유지함(zombie) → 기본 빌드에서 글리치 없음(사용자 확인)
- 다음 후보: 어떤 CPU 쓰기가 그 surface를 건드리는지 찾기(IOSurface lock 추적 등). 또는 GPU IO-coherency(GPU 페이지 테이블 캐시 속성)로 청소 자체를 없애기
- **IO-coherency 시험** (패치 1034, `marblegpucoherent=1`, `gpucoherent-1.log`): BO를 WB 캐시(MAIR 0, inner shareable)로 매핑하고 캐시 관리를 전부 생략
  - submit 0.03 ms, 스크롤도 더 부드러움
  - 그러나 깜빡임이 더 심해짐(사용자) → 이 방식으로는 Adreno가 CPU 캐시를 snoop하지 않음. vendor DT의 kgsl SMMU에도 `dma-coherent` 없음
  - 기본값은 꺼짐
- **R3d 결론**:
  - 남은 병목은 submit마다 큰 렌더 타깃의 캐시 청소
  - 줄이는 세 방법(합치기, 청소 건너뛰기, coherency)은 모두 글리치를 냄
  - 기본 빌드(60 Hz, 콘솔 끔, 목록 BO 청소, 지연 해제)는 글리치 없음
- **IO-coherency 방향 시험** (`marblegpucoherent=2`: WB 매핑 + 청소 유지): 깨끗함 → **GPU는 CPU 쓰기를 snoop하지 않음**. coherency로는 청소를 없앨 수 없음
- **IOSurface seed** (패치 1035): SweetSurface는 쓰기 unlock마다 seed를 올림. MarbleMetal → marbledrm → 커널(selector 8)로 BO에 surface ID를 붙이고, seed가 그대로면 청소 생략
  - 11 MB 렌더 타깃은 처음 한 번만 청소됨(`gpuseed-3.log`). 글리치 없음
- 남은 청소: Mesa의 4 MiB 힙 블록(명령 스트림, 상태)
  - WC 매핑 시도 실패: `pmap_set_cache_attributes`는 패닉, 물리 descriptor 매핑은 실제로 WC가 안 돼서 첫 submit에서 CP 행
  - 대신 힙 블록을 **256 KiB**로(`mesa-ios.patch`)
- **결과** (`gpuheap-4.log`, 설정 스크롤):
  - submit당 청소 0.14–0.2 ms(약 1.7 MB). 이전 1–1.5 ms(12–21 MB)
  - 명령 버퍼 65/s(이전 15–22), draw당 0.068 ms, encode 9 ms, 글리치 없음
  - 체감은 여전히 버벅임(사용자). 남은 후보: CA 렌더 스레드 CPU(초당 draw 약 5700, submit 약 1170), 가짜 vsync와 CA 프레임 페이싱
- **프레임 페이싱** (패치 1036, `fbpace-1..2.log`): 2초마다 swap 간격 분포, 표시 전에 덮인 프레임, 패널 복사, vsync 틱 간격을 로그로
  - vsync 타이머가 패널 복사(2–4 ms) 뒤에 16.667 ms를 다시 예약해서 실제로는 **19–22 ms**마다 울렸음
  - CA가 이 틱에 맞춰 프레임을 내서 17/34 ms 간격이 섞였고, 약 20%가 표시 전에 덮였음
  - → 절대 시각(이전 목표 + 16.667 ms)으로 예약. 최대 틱 17.7 ms
  - 스크롤 **훨씬 부드러워짐**(사용자). 약간의 글리치는 남음
