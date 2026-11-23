# marble-shim 설계 — ABL에서 XNU로 가는 부트 shim

작성: 2026-11-21. 상태: 설계 단계이고, 실기기에서 검증한 것은 아직 없음.
선행 문서: [hardware-inventory.md](hardware-inventory.md)

참고 소스 (scratchpad에서 직접 읽은 것):
- ios-sweet `shim/` (MIT, 2026-10-23 `45263be`). SM7150 대상. ABL → shim → XNU 경로를 실제로 성공시킨 구현.
- open-mapple `mapple_loader/shim/qcom/` (MIT). ios-sweet shim의 일반화 버전으로, 메모리 홀 목록, 시리얼/시드, MDP 레지스터 기반 splash 탐지가 추가됨.
- Qualcomm ABL `LA.VENDOR.1.0.r2-17000-WAIPIO.QISI15.0`: `QcomModulePkg/Library/BootLib/BootLinux.c`, `FastbootLib/FastbootCmds.c`

---

## 1. 목표 / 비목표

**목표**
- 아무것도 플래시하지 않고 `fastboot boot marble-shim.img` 한 번으로 XNU에 진입.
- 재부팅하면 Android로 그대로 돌아감.
- shim이 실패하면 화면에 원인을 표시하고, 자동으로 fastboot 모드로 리셋.

**비목표 (shim 범위 밖)**
- 디스플레이 재초기화, 클럭/레귤레이터 설정. ABL이 남긴 상태를 그대로 사용함.
- 듀얼부트, 영구 설치.
- iOS 17+ 대응 (PAC 키, SPTM 등). 1단계는 iOS 16.7.x와 iPhone X ADT만 다룸.

## 2. 부트 체인

```
PBL → XBL → (Gunyah @EL2, TZ @EL3) → ABL (언락)
  └─ fastboot boot marble-shim.img   ← boot.img header v2
       kernel  = shim Image (arm64 Linux 헤더를 흉내 냄)
       ramdisk = XNU payload ("MARBLXNU": kernelcache 세그먼트 + ADT + cmdline)
       dtb     = stock vendor_boot에서 뽑은 base DTB (ukee/cape)
  └─ ABL: DTB 선택 (msm-id 591, board-id 0x10008) + flash dtbo 오버레이 적용
          + /chosen(initrd, bootargs, kaslr-seed), memory 노드 채움
          → shim(x0 = DTB), EL1, MMU/D-cache off
  └─ shim: FDT 파싱 → splash FB 탐지 → 메모리 홀 계산
          → XNU 세그먼트 복사, ADT 패치, boot_args 작성
          → XNU _start(x0 = boot_args PA), MMU off
```

EL1에서 시작함: SM8450 계열은 Gunyah 하이퍼바이저가 EL2를 점유하고 있음 (`gh_*` 모듈, `hyp_mem`, `qheebsp_reserved_mem` 근거). iOS 16 XNU는 EL1 커널이라 문제없음.

## 3. 핵심 결정: boot image header v2를 사용

marble의 stock은 header v4 + vendor_boot 구성임. 하지만 **ABL은 플래시된 이미지가 아니라 `fastboot boot`으로 받은 이미지의 헤더 버전을 보고 부팅 경로를 정함** ✅:

- `FastbootCmds.c:2789 CmdBoot`: 받은 이미지를 `Info.Images[0]`로 넘김. 헤더 버전 제한은 없음.
- `BootLinux.c:945`: `HeaderVersion < 3`이면 vendor_boot를 아예 읽지 않음.
- `BootLinux.c:487-495`: v2이면 DTB를 **부트 이미지 자체의 dtb 섹션**에서 찾음.
- `BootLinux.c:512 LoadAndValidateDtboImg`: dtbo는 버전과 관계없이 flash의 dtbo 파티션에서 적용함. marble 오버레이(터치, PMIC 등)가 그대로 들어오므로 오히려 좋음.

그래서 ios-sweet과 같은 **v2 이미지 + stock base DTB 동봉** 방식을 1안으로 함.

⚠️ 위험: Xiaomi가 ABL을 수정해서 v2를 거부할 수 있음. 이 경우 2안으로 감.

**2안 (fallback): v4 이미지 + flash vendor_boot 사용**
- ABL이 램디스크를 `vendor_ramdisk ‖ 우리 ramdisk ‖ bootconfig` 순서로 이어 붙이고 (`BootLinux.c:848-876`), `/chosen` initrd 범위는 그 전체를 가리킴.
- 따라서 shim은 initrd 범위 안에서 페이지 단위로 payload magic을 스캔해야 함. vendor_ramdisk 크기만큼 오프셋이 생기기 때문.
- 스캔 코드는 1안에서도 넣어 둠 (비용이 거의 없음).

## 4. 메모리 맵

DRAM은 `0x80000000`부터 시작함. 8 GB 모델은 대략 `0x80000000–0x100000000`(2 GB)와 `0x880000000~`(6 GB)일 것 ⚠️ (`/proc/iomem`으로 확인 필요).

`cape-reserved-memory.dtsi` 기준 carveout ✅:

| 범위 | 내용 |
|---|---|
| `0x80000000–0x80600000` | hyp_mem (Gunyah) |
| `0x80600000–0x85e00000` | XBL log, AOP, smem, cpucp, cdsp heap, video |
| `0x88000000–0xa2e00000` | SLPI, CDSP, IPA, GPU microcode, SPSS, **MPSS 306 MiB**, CVP, camera, ADSP |
| `0xa6b80000–0xa7000000` | xbl_ramdump, xbl_sc, global_sync |
| `0xa7000000–0xa7400000` | **ramoops** (Xiaomi, console 2 MiB + pmsg 2 MiB) |
| `0xb8000000–0xbab00000` | **cont_splash** (43 MiB) |
| `0xe0000000–0xea000000` | qheebsp, cpusys_vm, hyp_reserved, **trust_ui_vm 74 MiB**, tz_stat, tags, qtee |
| 동적 | sp_mem 16 MiB 등 (`alloc-ranges`라서 FDT에 위치가 안 나옴) |

ABL이 이미지를 놓는 위치 ✅ (`BootLinux.c:157-215`): UEFI `QueryBootParams`가 돌려준 `[KernelLoadAddr, +KernelSizeReserved)` 창 안에 커널(shim)을 앞쪽에 놓고, 램디스크(payload)를 창의 끝에 놓고, DTB를 램디스크 아래 2 MiB 자리에 놓음. 창의 실제 크기는 ⚠️. 이 크기가 payload 크기의 상한이 됨.

**XNU 배치 방침**
- 1단계: `phys_base`를 상위 뱅크에 둠. **M1 실측 결과: `0x840000000`부터 5 GiB가 연속 (§11)**. (원래 추정은 `0x880000000`이었음.) carveout이 없는 연속 영역이고, Apple의 DRAM base(`0x800000000`)와도 대역이 가까움. `mem_size`는 그 뱅크 크기에서 여유분을 뺀 값으로 시작.
- 하위 2 GB는 XNU에 넘기지 않음. 그러면 carveout 문제를 통째로 피할 수 있음. 다만 FB(`0xb8000000`)와 ramoops(`0xa7000000`)는 XNU에서 디바이스 메모리로 매핑해서 사용.
- 2단계: open-mapple `holes.c` 방식으로 넘어감. `/reserved-memory` 전체, payload, DTB를 홀 목록으로 만들어 패치된 XNU pmap에 전달하고, 하위 뱅크도 사용.
- payload가 XNU 목적지와 겹치는지 확인하는 로직(ios-sweet `loader.c`)은 유지.

## 5. marble 상수 (ios-sweet 대비 바뀌는 값)

| 항목 | sweet (SM7150) | **marble (SM7475)** | 근거 |
|---|---|---|---|
| GICD | `0x17a00000` | **`0x17100000`** | `cape.dtsi:584` |
| GICR | `0x17a60000`, PE stride `0x20000` | **`0x17180000`, stride `0x40000`** | `redistributor-stride`. `find_gicr()` 루프의 보폭도 바꿔야 함 |
| 가상 타이머 INTID | 19 (비표준) | **27** (PPI 11) | `cape.dtsi:616` |
| 물리 타이머 INTID | 18 | **30** (PPI 14) | 〃 |
| 타이머 주파수 | 19.2 MHz | 19.2 MHz | 〃 |
| CPU MPIDR | `0x000–0x700` | `0x000–0x700` | `cape.dtsi` cpu@N00 |
| splash FB | `0x9c000000` | **`0xb8000000`** (최대 `0x2b00000`) | `cape-sde-display.dtsi:33` |
| FB 크기 | 1080×2400 | 1080×2400, **실제 stride와 포맷은 MDP에서 읽음** | §6 |
| MDP base | `0x0ae00000` | `0x0ae00000` | `cape-sde-common.dtsi:5` |
| SSPP offsets | VIG 0x5000.., DMA 0x25000.. | VIG `0x5000/7000/9000/b000`, DMA `0x25000/27000/29000/2b000` | `cape-sde-common.dtsi:109` |
| INTF (DSI) | | `0x36000` (INTF1) | `cape-sde-common.dtsi:62` |
| IMEM restart_reason | `0x146aa65c` | `0x146aa65c` (imem `0x146aa000` + `0x65c`) | `cape.dtsi:2201-2215` |
| ramoops | | `0xa7000000`, 4 MiB | `xiaomi-sm8475-common.dtsi:199` |
| UFS HC | `0x1d84000` | `0x1d84000` | `cape.dtsi:1916` |
| PS_HOLD | `0x0c264000` | ⚠️ DT에서 못 찾음. 우선 PSCI `SYSTEM_RESET`만 사용 | |
| 금지 GPIO | | TLMM 28–31, 36–39 | `cape.dtsi` tlmm |

## 6. 모듈 구성

open-mapple `shim/qcom`을 베이스로 fork하고, 차이점은 `marble.h` 한 곳에 모음.

```
shim/
  start.S      arm64 Image 헤더, EL1 진입, 스택, 벡터, PSCI secondary 진입점   (거의 그대로)
  shim.c       마일스톤별 진단 → loader 호출                                   (상수만 교체)
  marble.h     §5의 상수 전부                                                   (신규)
  fdt.c        /chosen(initrd, bootargs, kaslr-seed), /memory, /reserved-memory  (그대로)
  holes.c      reserved-memory + payload + DTB → 홀 목록                         (MTK 전용 #ifdef 제거)
  panel.c      SSPP 레지스터로 splash 주소/stride/포맷 탐지                      (SDE 8.x 오프셋, autorefresh 제거)
  console.c    FB 텍스트 콘솔 + ramoops 동시 기록                                (ramoops 미러 추가)
  loader.c     payload 탐색(magic 스캔), 세그먼트 복사, ADT 패치, boot_args, 점프 (스캔 추가)
  identity.c   androidboot.serialno → ADT serial, kaslr-seed → random-seed       (그대로)
  ufs.c        (진단용) UFS 읽기 테스트                                         (그대로)
tools/
  mkpayload.py kernelcache → MARBLXNU payload (fixup 해결, ADT 생성)
  mkadt.py     iPhone X(D22AP) ADT + marble 값
  mkshimimg.sh mkbootimg --header_version 2 … --dtb stock-base.dtb
```

**panel.c 차이점.** marble은 **video mode** 패널이라 MDP가 매 프레임 SSPP 주소에서 직접 스캔아웃함. 그래서 sweet의 command mode용 autorefresh/TE 처리는 필요 없음. 활성 SSPP(대개 DMA 파이프)에서 `SRC0_ADDR`, `YSTRIDE0`, `SRC_FORMAT`, `SRC_SIZE`를 읽어 FB 위치를 정하고, 읽은 값이 비정상이면 DT 기본값(`0xb8000000`, 1080×2400, stride 4320)으로 대체함.

**ramoops 미러.** 시리얼 포트가 없으므로 shim 콘솔 출력을 `0xa7000000`의 ramoops console 영역에 pstore 형식으로 같이 씀. 리셋 후 Android(또는 TWRP/OrangeFox)에서 `/sys/fs/pstore/console-ramoops*`로 회수함. 이건 ⚠️ 리셋 과정에서 DRAM 내용이 유지된다는 전제가 필요하고, Xiaomi의 warm reset이 이를 보장하는지 확인해야 함.

## 7. 빌드 / 이미지

```bash
# 1. stock vendor_boot에서 base DTB 추출 (한 번만)
python3 unpack_bootimg.py --boot_img vendor_boot.img --out vb && cp vb/dtb stock-base.dtb
```

```bash
# 2. shim + payload → v2 boot.img
mkbootimg --header_version 2 --kernel out/Image --ramdisk out/payload.bin --dtb stock-base.dtb --base 0 --kernel_offset 0x8000 --ramdisk_offset 0x1000000 --tags_offset 0x100 --dtb_offset 0x1f00000 --pagesize 4096 --os_version 15.0.0 --os_patch_level <stock과 같거나 그 이후> --cmdline "console=null" -o out/marble-shim.img
```

```bash
# 3. 테스트 (RAM 부팅, 아무것도 쓰지 않음)
fastboot boot out/marble-shim.img
```

- `vendor_boot.img`는 루팅된 기기에서 `dd`로 뽑거나 stock fastboot ROM에서 가져옴.
- `stock-base.dtb`에는 여러 DTB가 이어 붙어 있음 (ukee, cape, waipio 변종). ABL이 msm-id/board-id로 골라냄.
- ⚠️ `os_patch_level`: ios-sweet은 2035-06으로 설정했음. AVB가 unlocked 상태라 롤백 체크가 의미 없을 가능성이 높지만, ABL 동작을 보고 결정.

## 8. 마일스톤

각 단계는 "실패해도 자동으로 fastboot로 복귀"를 전제로 함 (IMEM restart_reason = `0x77665500` → PSCI reset).

| # | 내용 | 완료 기준 |
|---|---|---|
| **M0** | v2 이미지를 ABL이 받아 shim이 실행됨 | `0xb8000000`에 단색이 칠해짐. 칠해지지 않으면 2안(v4)으로 전환 |
| **M1** | FDT 덤프 | 화면에 DTB 주소, magic, initrd 범위, `/memory` reg, reserved 개수, 패널 이름(bootargs)이 표시됨 |
| **M2** | CPU / PSCI / SMP | `ID_AA64ISAR1_EL1`의 **APA/API/GPA(PAC)**, `ID_AA64MMFR0` **TGran16 지원** 확인. PSCI 버전 확인. CPU_ON으로 7개 코어 MPIDR 응답 |
| **M3** | GIC / 타이머 | GICR(stride `0x40000`)를 찾고, vtimer INTID 27이 100 Hz로 들어옴, SGI 1 |
| **M4** | MMU + 캐시 on 성능, ramoops 미러 | FB fill 시간 비교. 리셋 후 pstore에서 shim 로그를 회수 |
| **M5** | XNU 핸드오프 | payload를 찾고 세그먼트를 복사한 뒤 점프. XNU 초기 fbcon 출력(패치 필요) 또는 panic 화면이 뜸 |

M2에서 **16K granule 미지원**이 나오면 큰 문제임. hackiosx 포팅 문서에 "일부 작은 코어에서 16 KB 페이지가 실패할 수 있다"는 언급이 있음. A510이 여기에 해당하는지는 확인하지 못했으므로, 8개 코어 모두에서 `TGran16`을 읽어 확인해야 함. 이 경우 대안은 두 가지: (a) 큰 코어(A710/X2)만 켜고 A510은 끄기, (b) 4K 페이지 XNU 빌드 (iOS 유저랜드와 호환되지 않을 위험).

## 9. 위험 요소와 대응

| 위험 | 영향 | 대응 |
|---|---|---|
| Xiaomi ABL이 v2를 거부 | M0 실패 | 2안 (v4 + 램디스크 magic 스캔) |
| ~~`KernelSizeReserved` 창이 작음~~ | ✅ 해소 (M0): 창 ≈ 256 MiB (`0xA8000000–0xB8000000`) | — |
| ~~A510의 16K granule~~ | ✅ 해소 (M0): A510 TGran16=1 | 나머지 코어는 M2에서 확인 |
| Gunyah 소유 메모리, 동적 carveout (`alloc-ranges`) | XNU가 그 메모리를 쓰면 즉시 abort | 1단계는 상위 뱅크만 사용. 동적 영역은 `/proc/iomem`과 FDT의 실제 값으로 홀 목록 작성 |
| EL1 물리 타이머 트랩 (M3에서 확인) | `CNTP_*` 접근 시 UNDEF | XNU는 가상 타이머(CNTV, INTID 27)만 사용. rtclock/idle 코드에서 CNTP를 쓰면 패치 |
| APSS watchdog | 몇 분 뒤 리셋 | M1~M4에서 실행 시간을 늘려 관찰. 필요하면 XNU에 watchdog pet 드라이버 추가 (ios-sweet은 `wdt=-1`로 유저랜드 쪽만 처리) |
| DSC video FB 포맷 오판 | 화면이 깨짐 | panel.c의 SSPP 값을 화면에 덤프해서 확인 |
| 대용량 `fastboot boot` 후 ABL 행 | 테스트 지연 | ios-sweet NOTES의 사례: 재진입 필요. `fastboot getvar` 반복 금지 |

## 10. 시작 전 체크리스트

- [ ] 부트로더 언락 (`fastboot flashing unlock` / Mi Unlock)
- [ ] `persist`, `modemst1`, `modemst2`, `fsg`, `fsc`, `boot_a/b`, `vendor_boot_a/b`, `dtbo_a/b` 백업
- [ ] `/sys/firmware/fdt`, `/proc/iomem`, `/proc/cmdline`, `/proc/cpuinfo` 덤프 ([hardware-inventory.md §12](hardware-inventory.md))
- [ ] stock `vendor_boot`에서 `stock-base.dtb` 추출
- [ ] cross toolchain (`aarch64-linux-gnu-gcc` 또는 clang `--target=aarch64-none-elf`), `mkbootimg`
- [ ] M0 shim (FB 단색 칠하기 + 20초 후 fastboot 복귀)만으로 첫 테스트

---

## 11. 실기기 결과 기록

### 2026-11-21 — M0, header v4 (2안) ✅

- 기기: POCO F5 `marble`, 포팅 ROM(Android 17, S23 표시) + 순정 vendor `OS3.0.4.0.VMRMIXM`, slot `a`, unlocked (`orange`), 루트 없음
- 이미지: `shim/out/marble/marble-shim-m0-v4.img` (header v4, kernel 80 KiB, 빈 cpio, cmdline `m0.hold=1`)
- `fastboot boot`: `Sending OKAY`, `Booting OKAY`
- 결과: **남색 화면 + 글자 표시** → 아래 항목이 확인됨
  - Xiaomi ABL이 v4 이미지를 받아서, 폰의 vendor_boot DTB와 함께 shim을 실행함
  - splash 표면이 `0xb8000000`에 있고, stride 4320으로 글자가 정상 표시됨
  - 따라서 **2안만으로 DTB를 추출하지 않고도 bring-up을 진행할 수 있음.** 1안(v2)의 수용 여부는 별도로 확인 필요
- 참고: Xiaomi ABL에서 `fastboot getvar`(product, current-slot, unlocked)를 실행했지만 멈춤 현상은 없었음

**화면 값 (사진 판독)**

| 항목 | 값 | 해석 |
|---|---|---|
| 색 막대 | 빨강 · 초록 · 파랑 · 흰색 순서 정상 | splash 포맷 **a8r8g8b8 확인**. stride `0x10E0`(4320) 정상 |
| EL | 1 | 예상대로 EL1 (EL2는 Gunyah) |
| IMAGE | `0xA8000000` | **ABL 커널 로드 주소** (`KernelLoadAddr`). ramoops(`0xA7000000–0xA7400000`) 바로 위 |
| FDT | `0xB7205000`, `0x9ED52` (≈636 KiB) | magic 정상. 2 MiB 슬롯 안에 있음 |
| INITRD | `0xB7406000 – 0xB7FFE53C` (≈12 MiB) | vendor ramdisk + 우리 cpio + bootconfig. 끝이 `0xB8000000` 바로 아래 → **ABL 로드 창 ≈ `0xA8000000–0xB8000000` (256 MiB)** |
| MEM0 / SIZE0 | `0x80000000` / `0x6A000000` | 첫 뱅크 `0x80000000–0xEA000000`. qtee carveout 끝에서 잘림 |
| BANKS | 5 | `/memory` reg 엔트리 5개. 전체 목록은 M1에서 덤프 |
| RESV | `0x36` = 54 | reserved-memory 노드 54개 |
| ARGS | `0x3E3` = 995 B | bootargs 길이 |
| PANEL | M16T 36 02 0A | 이 기기의 패널 변종 |
| MIDR | `0x410FD463` | ARM **Cortex-A510 r0p3** (부트 CPU = 작은 코어) |
| MPIDR | `0x81000000` | **MT=1** (affinity 이동). 코어 번호는 Aff1 → DT의 `cpu@N00`과 일치 |
| ISAR1 | `0x0010011101211052` | **APA=5 (FEAT_FPACCOMBINE까지, QARMA5)**, API=0, **GPA=1**, LRCPC=2, I8MM=1 |
| ISAR2 | 0 | QARMA3 없음 |
| MMFR0 | `0x0000022200101122` | **PARange=2 (40-bit PA)**, ASID 16-bit, **TGran16=1 (16K 지원)**, TGran4/64 지원, stage-2 16K 지원 |
| CNTFRQ | `0x124F800` | 19.2 MHz ✅ |
| PSCI | V=`0x10001`, SMCCC=`0x10001`, RST2 FEATURES=0 | PSCI 1.1, SMCCC 1.1, **SYSTEM_RESET2 지원** |

**결론**
- **PAC: 있음.** 표준 QARMA5 PAuth에 FPAC가 결합된 수준이라, arm64e 유저랜드의 PAC 명령은 하드웨어로 실행 가능함. 단, 두 가지 차이가 있음 (⚠️ 추론):
  - Apple XNU의 키 관리는 Apple 전용 시스템 레지스터를 쓰므로 패치가 필요함.
  - FPAC 때문에 인증 실패가 즉시 트랩됨. Apple A12–A14는 독(poison)값을 남기는 방식이라 동작 의미가 다름.
- **16K 페이지: A510에서 지원.** §8 M2의 최대 위험이 해소됨. A710/X2 코어도 M2에서 코어별로 확인할 것.
- **payload 예산:** ABL 창 약 256 MiB에서 FDT·initrd 영역을 빼면 약 240 MiB. iOS 16 kernelcache(수십 MiB)와 ADT는 충분히 들어감. §9의 "창이 작음" 위험은 해소됨.
- **reboot-to-fastboot 후보:** PSCI `SYSTEM_RESET2` 지원. 웜 리셋이면 DRAM이 유지되므로 ramoops 회수에 유리함 (M4에서 확인).
- **다음:** M1에서 `/memory` 5개 뱅크 전체, reserved-memory 54개, bootargs 본문을 덤프함. M2에서 8코어 SMP와 코어별 ID 레지스터를 확인함.

### 2026-11-21 — M1~M3 코드 준비 (실기기 미실행)

- `shim/` 5페이지 구성: 0 M0 요약 / 1 메모리 뱅크·initrd·bootargs / 2 reserved-memory 전체 / 3 SMP (CPU_ON + 코어별 ID) / 4 GICv3·타이머·SGI. EL1 물리 타이머는 페이지 4를 띄운 **뒤에** 시험함
- QEMU(`virt,gic-version=3`, `-smp 8`, reserved-memory를 넣은 시험 DTB)에서 확인한 것:
  - 8코어 CPU_ON이 모두 OK, AFFINITY_INFO는 부트 코어만 ON이고 나머지는 OFF
  - vtimer 25회/300 ms, SGI 10/10, ptimer 25회
  - reserved-memory 표시: no-map, 다중 reg, 동적 영역, 상위 뱅크 주소 모두 정상
  - 전체 흐름이 PSCI 리셋까지 정상 종료
- 실기기에서 볼 것: 메모리 5뱅크와 reserved 54개의 실제 배치, X2/A710 코어의 PAC·16K, Gunyah 아래에서 GIC 재분배기 stride(`0x40000`)와 affinity(MT=1) 매칭, vtimer/ptimer 동작
- 이미지: `shim/out/marble/marble-shim-v4.img`

### 2026-11-21 — M1~M3 실기기 ✅ (EL1 물리 타이머만 ❌)

이미지는 `marble-shim-v4.img` (`shim.hold=1`). 페이지 0~4가 모두 정상으로 나왔고, 마지막 EL1 물리 타이머 시험에서 예상했던 PANIC이 났음.

**M1 — `/memory` (5개 reg 엔트리, 합계 7951 MiB = 8 GB 모델)**

| # | 범위 | 크기 |
|---|---|---|
| 0 | `0x0080000000 – 0x00EA000000` | 1696 MiB |
| 1 | `0x00F4600000 – 0x0100000000` | 186 MiB |
| 2 | `0x0800000000 – 0x0839700000` | 919 MiB |
| 4 | `0x0839D00000 – 0x083BB00000` | 30 MiB |
| 3 | `0x0840000000 – 0x0980000000` | **5120 MiB (연속)** |

- 빠진 영역: `0xEA000000–0xF4600000`(166 MiB), `0x839700000–0x839D00000`(6 MiB), `0x83BB00000–0x840000000`(69 MiB). 합계 약 241 MiB이고, Gunyah, TZ, 다른 VM 몫으로 보임 (⚠️ 추정)
- 상위 DRAM은 **`0x800000000`부터 시작**함. Apple SoC의 DRAM base와 같은 주소
- initrd `0xB7406000–0xB7FFE53C`(12257 KiB), kaslr-seed와 rng-seed 있음
- bootargs(997 B)에서 확인한 것:
  - `mtdoops.fingerprint=24.0-20261103-NIGHTLY-marble` → **flash의 vendor_boot는 LineageOS 24.0 nightly(2026-11-03) 빌드.** 따라서 DTB는 인벤토리에서 분석한 LineageOS `sm8450-devicetrees` 소스와 같은 계열임
  - `console=ttyMSM0,115200n8`, `msm_geni_serial.con_enabled=0`
  - `msm_drm.dsi_display0=qcom,mdss_dsi_m16t_36_02_0a_dsc_vid`
  - `block2mtd.block2mtd=/dev/block/sda15,2097152`, `mtdoops.*`: Lineage가 oops 로그를 `sda15`에 기록함. 나중에 로그 회수 경로로 쓸 수 있음
  - `bootinfo.pureason=0x40001`, `bootinfo.pdreason=0x2`, `hwid.project=15`

**M1 — `/reserved-memory` (54개 노드: 고정 603 MiB, 동적 452 MiB)**
- 고정 영역은 모두 하위 4 GB 안에 있음. `cape-reserved-memory.dtsi`와 일치 (hyp `0x80000000`, MPSS `0x8BC00000`+`0x13200000`, ADSP, CDSP, SLPI, IPA, SPSS, qheebsp/cpusys_vm/hyp_reserved/trust_ui `0xE0000000~`, tz_stat, tags, qtee `0xE9B00000`+`0x500000`)
- ramoops `0xA7000000`+`0x400000`, splash `0xB8000000`+`0x2B00000` (splash는 no-map 아님)
- `trust_ui_vm_region`, `ramoops_region`은 reg/size가 표시되지 않음. 다른 셀 형식이거나 비활성 노드로 추정
- 동적 16개: sp, linux,cma(32 MiB), va_md_mem, user_contig, qseecom(20 MiB), non_secure_display(164 MiB), demura_heap(40 MiB), qseecom_ta, cnss_wlan, audio_cma, adsp_heap, sdsp, cdsp_eva, mem_dump(48 MiB) 등. 모두 Linux가 하위 영역(`alloc-ranges`)에서 잡는 몫이라 XNU에는 해당 없음
- **상위 5 GiB 뱅크(`0x840000000–0x980000000`)에는 reserved 영역이 하나도 없음**

**M2 — SMP: 8코어 모두 ✅**

| CPU | MPIDR | 코어 | rev | PAC | 16K | PA |
|---|---|---|---|---|---|---|
| 0 (부트) | `0x81000000` | A510 | r0p3 | APA5 GPA1 | TG16=1 | 40-bit |
| 1–3 | `0x81000100–300` | A510 | r0p3 | APA5 GPA1 | TG16=1 | 40-bit |
| 4–6 | `0x81000400–600` | A710 | r2p0 | APA5 GPA1 | TG16=1 | 40-bit |
| 7 | `0x81000700` | X2 | r2p0 | APA5 GPA1 | TG16=1 | 40-bit |

- PSCI CPU_ON이 7개 모두 OK. CPU_OFF 후 AFFINITY_INFO는 `N F F F F F F F`(부트 코어만 ON)
- **모든 코어가 PAC와 16K를 지원.** 16K 때문에 코어를 꺼야 할 위험은 완전히 해소됨
- 모든 코어가 `SVE0`: SVE가 숨겨져 있음 (Gunyah 또는 펌웨어). Apple 코어도 SVE가 없으므로 iOS와는 무관
- MMFR2 `0x1221011110101011`: VARange 0(48-bit VA)

**M3 — GIC / 타이머**
- GICD `0x17100000`: TYPER `0x0168001F`(SPI 992개, LPI 있음, **SecurityExtn=0**), IIDR `0x47000070`(구현자 코드 `0x070`, ARM의 `0x43B`가 아님), PIDR2 ArchRev 3
  - → **Gunyah가 에뮬레이션하는 가상 GICv3로 판단** (⚠️ IIDR 해석은 추정)
- 재분배기 8개: `0x17180000 + n×0x40000`, affinity `0x000…0x700`(Aff1 = 코어 번호), 7번이 LAST. **stride `0x40000` 확인**
- GICD_CTLR `0xD0 → 0xD3`, WAKER `6 → 0`, IGROUPR0는 처음부터 `0xFFFFFFFF`, ICC_SRE_EL1 = 1 (sysreg 인터페이스 사용 가능)
- **vtimer(INTID 27): 300 ms에 정확히 30회 ✅**, **SGI 1: 10/10 ✅**
- **EL1 물리 타이머: ❌ UNDEF.** PANIC 내용: `STAGE gic ptimer`, `ESR 0x02000000`(EC=0 Unknown, IL=1), `ELR 0xA80051F8`(`cntp_*_el0` 쓰기), `X1=0x1E`(30)
  - → Gunyah가 `CNTP_*` 접근을 트랩하고 UNDEF를 주입함. `CNTPCT_EL0` 읽기는 문제없음 (지연 루프가 이 레지스터로 동작함)
  - → **XNU는 가상 타이머(CNTV, INTID 27)만 써야 함.** XNU의 rtclock이 물리 타이머를 쓰는 부분이 있으면 패치 대상 (ios-sweet도 SM7150에서 vtimer INTID 19를 사용)

**XNU 배치에 대한 결론 (§4 갱신)**
- 1단계: `phys_base = 0x840000000`, `mem_size = 5 GiB`(`0x140000000`). carveout이 없는 단일 연속 영역
- 2단계 (선택): `0x800000000`부터 시작하고, 홀 2개(`0x839700000–0x839D00000`, `0x83BB00000–0x840000000`)를 홀 목록으로 넘기면 약 6 GiB 사용 가능. 하위 4 GB는 계속 제외

### 2026-11-21 — M5a: XNU 로더 + 시험 커널(tk) (QEMU ✅, 실기기 대기)

- `shim/loader.c`: initrd 안에서 payload magic(`MARBLXNU`, ios-sweet의 `SWEETXNU`도 허용)을 **바이트 단위로 스캔**함. v4에서는 vendor ramdisk가 앞에 붙으므로 오프셋이 임의임
  - 헤더 검증 항목: 버전, 세그먼트 범위, entry, `[phys_base, mem_size)`가 하나의 `/memory` 뱅크 안에 있는지, 그리고 payload·FDT·FB·shim·static reserved와 겹치지 않는지
  - 세그먼트 복사는 정렬된 64비트 접근만 씀. 원본이 어긋나 있으면 두 워드를 합쳐서 복사함
  - ADT와 boot_args(Revision 2)를 놓고, GIC를 정지한 뒤 MMU off 상태로 `x0 = boot_args`를 넘기며 점프
- payload 헤더 형식은 ios-sweet `mkpayload.py`와 바이트 단위로 같음 → ios-sweet 도구로 만든 XNU payload를 그대로 받을 수 있음
- payload가 있으면 shim은 바로 페이지 5(핸드오프)로 감. `shim.diag=1`이면 진단 페이지 0~4를 먼저 돌림
- marble은 `PTIMER_TRAPS=1`: EL1 물리 타이머 시험을 건너뜀 (M3 결과)
- `shim/tk.c` + `tools/mkpayload_tk.py`: 가짜 XNU. boot_args 전체를 표시하고, ADT 복사본을 검증하고, `[physBase, physBase+memSize)` 전체에 64지점 쓰기/읽기 RAM 탐침을 함
- QEMU (`-m 8G`, 13바이트 접두부로 정렬 어긋남을 흉내):
  - payload를 initrd `+0xD`에서 찾음
  - tk가 physBase에 로드됨, boot_args REV 2 / VER 2, ADT magic OK·불일치 0바이트, RAM 탐침 63/63 OK ✅
- 개발 중 버그 2개를 수정함:
  - (a) 4바이트 정렬 스캔이 어긋난 payload를 놓침 → 바이트 단위 스캔으로 변경
  - (b) strict aliasing 때문에 `uint64_t` 복사 뒤의 `uint32_t` 헤더 필드 읽기 순서가 바뀜 → `-fno-strict-aliasing` 추가
- 폰 이미지: `shim/out/marble/marble-shim-tk-v4.img` (tk: phys `0x840000000`, 5 GiB, `tk.hold=1`)

## 12. M5b 계획 — 진짜 XNU

**기반:** ios-sweet XNU (MIT). 구성은 xnu-8796(iOS 16 세대)에 패치 0001–0081을 얹은 것이고, 빌드는 blacktop/darwin-xnu-build로 함.
- SWEET machine config는 VMAPPLE을 바탕으로 만든 것이라 GICv3, vtimer, PSCI SMP, framebuffer 콘솔, 내장 HFS/AMFI/IOSurface/IOMFB/HID 패치를 모두 포함함
- payload 형식이 같으므로 shim 쪽 변경은 필요 없음

**marble에 맞게 바꿀 것** (sweet → marble):

| 항목 | sweet 값 | marble 값 | 위치 |
|---|---|---|---|
| vtimer INTID | 19 | **27** | `SWEET_VTIMER_INTID` (0004), ADT 값 (0017) |
| GICR 프레임 크기 | `GICR_PE_SIZE 0x20000` 고정 | **`0x40000`** (Gunyah vGIC, M3) | 0004 `SWEET.h` → ADT나 `GICR_TYPER`에서 읽도록 |
| GIC 보안 상태 | 2개 (TZ가 Group 0 소유) | **1개** (`SecurityExtn=0`, Gunyah) | 0004의 CTLR 비트 처리. M3에서는 `0x13` 쓰기로 동작 확인 |
| GICD/GICR 주소 | `0x17a00000/0x17a60000` | `0x17100000/0x17180000` | `mkadt.py` |
| DRAM | `PHYS_BASE`, `HIGH_PHYS_BASE 0x100000000` | **`0x840000000`, 5 GiB** | `mkadt.py` |
| FB | `0x9c000000` | `0xb8000000`, stride 4320 | `mkadt.py` `sweet-fbcon`, 0003/0061 |
| CPU | A55×6 + A76×2, `phys_id ≤ 0x500` 검사 | A510×4 + A710×3 + X2, MPIDR `0x000–0x700`, MT=1 | 0065/0078 `SweetCPU.cpp` |
| `-march` | `armv8.2-a+crypto` | 그대로 (모든 코어가 v8.2 이상) | 0004 |
| 물리 타이머 | — | 사용 금지 (UNDEF) | rtclock/idle에서 `CNTP_*`를 쓰는 곳 점검 |
| 터치 / 키 / UFS / USB / 배터리 | GT9896 I2C, SPMI(PM6150), UFS 2.x, … | GT9916S **SPI**, SPMI arb v7 **2버스**(PMK8350 PON, PM8350 GPIO6), UFS 3.1, DWC3+eUSB2, glink | 기기별 드라이버 → 처음에는 비활성/스텁 |

**순서**
1. **M5b-1:** 이 Mac(Xcode 27)에서 darwin-xnu-build로 ios-sweet 커널을 그대로 빌드하고, 우리 shim의 QEMU 경로(`qemu-tk`와 같은 방식, `-initrd`에 payload)로 부팅함. 빌드 환경과 payload 호환성을 폰 없이 검증하는 단계. ⚠️ ios-sweet CI는 macOS 13.5 SDK와 당시 Xcode를 썼으므로, Xcode 27에서 빌드가 깨질 위험이 있음
2. **M5b-2:** MARBLE machine config와 `mkadt.py`의 marble 값(위 표)을 적용하고 폰에서 부팅함. 완료 기준: XNU 초기 fbcon(`kprintf`) 텍스트가 화면에 출력됨. 이 시점부터 화면 사진만으로 디버깅하기 어려워지므로 M4(로그 회수)가 필요해짐
3. **M5b-3:** SMP 8코어, vtimer, 루트 파일시스템(ramdisk `rd=md0`부터 시작), launchd까지

### 2026-11-21 — M5a 실기기 ✅ (shim → tk 핸드오프)

- 이미지: `marble-shim-tk-v4.img`. `fastboot boot` → shim 페이지 5(사진은 놓침) → 15초 뒤 점프 → **tk 초록 화면**
- tk가 표시한 값:
  - EL 1, `LOADED AT 0x840000000`, `X0 0x84002C000` (= boot_args PA), **`LOADED AT PHYSBASE: YES`**
  - boot_args REV 2 / VER 2, VIRTBASE `0xFFFFFFF007004000`, PHYSBASE `0x840000000`, MEMSIZE `0x140000000`, TOPOFKERNELDATA `0x840030000`
  - VIDEO `0xB8000000` 1080×2400 ROW 4320 DEPTH 32, DEVICETREEP `0xFFFFFFF007020000` LEN `0x10000`, MEMSIZEACTUAL `0x140000000`, cmdline `tk.hold=1`
  - **ADT `0x84001C000`: MAGIC OK, 0 BAD BYTES**
  - **RAM PROBE `0x840000000–0x980000000`: 63 OK 0 BAD**
- 결론:
  - 로더 검증을 통과함 (점프했다는 사실 자체가 증거)
  - vendor ramdisk 뒤 임의 오프셋의 payload를 찾아내고, 정렬 병합 복사가 정상 동작함
  - boot_args와 ADT 배치가 맞음
  - **Gunyah stage-2가 상위 5 GiB 전체에 대한 EL1 쓰기/읽기를 허용함** → XNU의 RAM으로 확정
- 다음: §12 M5b-1 (ios-sweet XNU 로컬 빌드 → QEMU에서 shim으로 부팅)

### 2026-11-21 — M5b-1: ios-sweet XNU를 QEMU에서 shim으로 부팅 ✅

- 로컬 빌드 불가: xnu-8796에는 Xcode 15.x iig가 필요함 (Xcode 16 이후는 IORPC ABI 불일치, ios-sweet CI 주석 참고). 그리고 KDK 13.5가 필요한데 이 Mac에는 없음. 이 Mac에는 Xcode 27 beta만 있음
  - → 빌드는 GitHub Actions(macos-14)로 하기로 결정. `.github/workflows/xnu.yml`과 `third_party/ios-sweet/`(MIT, `45263be`), `xnu/marble-patches/`를 준비함 (원격 저장소 생성과 push는 아직 안 함)
- 검증에는 ios-sweet CI 아티팩트를 사용함: `xnu-kernel` (run 39158169212, 커밋 `fdad0de`, 2026-10-18), `kernel.development.sweet` (Mach-O arm64, 17.2 MB, SHA256 일치)
- 같은 커밋의 `mkadt.py --qemu` + `mkpayload.py`로 만든 `SWEETXNU` payload(16.6 MB) → 우리 shim(`BOARD=qemu`, FB `0x9c000000`) → `make qemu-xnu`
- 결과 (60초 시점 화면, `docs/m5b1-qemu-xnu-060.png`):
  - `iBoot version: sweet-shim`
  - SWEET platform expert, AMFI, AKS, WDT, IOSurface, HID, AppleCLCD(1080×2400 stride 4320 at `0x9c000000`), `SWEET CPU: cpu=0 ... SGI1 OK`, HFS, BSD 네트워크 스택
  - 마지막 줄 `Waiting on <dict>... IOMedia ... Apple_HFS`: 루트 디바이스를 기다리며 멈춤. QEMU에는 UFS나 램디스크가 없으므로 예상된 동작
- 결론: **우리 shim의 payload 탐지, 복사, ADT, boot_args 핸드오프가 실제 XNU에서 동작함** (ios-sweet 형식과 호환 확인). 남은 일은 커널과 ADT를 marble에 맞추는 것 (§12 M5b-2)

### 2026-11-21 — M5b-1 빌드 파이프라인 (GitHub Actions)

- 공개 저장소 https://github.com/oscar-jung/marble-ios 를 만들고 push함
- 첫 run이 2초 만에 취소됨: `The configuration 'macos-14-arm64-us-default' is not supported` → GitHub가 macos-14 이미지를 종료함
- 조사용 워크플로 `probe-runners.yml` 결과:
  - macos-15 (arm64/intel): Xcode 16.0–16.4, 26.0.1–26.3
  - macos-26: Xcode 26.0.1–26.6
  - **Xcode 15가 들어 있는 이미지는 없음**
- 대응: macos-15 + Xcode 16.4 + 호환 패치 `xnu/marble-patches/1000-xcode16-iig-kernelcontent.patch`
  - 패치 내용: xnu-11215에 있는 `IORPC.kernelContent` 필드를 xnu-8796.141.3에 추가하고, `IOUserServer`가 IORPC를 만드는 두 곳에서 그 필드를 채움
  - xnu-8796.141.3에 `git apply --check` 통과 확인
- run 44869356182 진행 중 (`make -k`로 오류를 한 번에 수집)
- **run 44869356182 ✅ (8분 4초):** Xcode 16.4 (16F6), MacOSX15.5 SDK, xnu-8796.141.3
  - ios-sweet 패치 81개와 `1000` 패치가 모두 적용됨. 건너뛴 것은 blacktop의 다른 macOS 버전용 패치 4개뿐 (ios-sweet CI에서도 같음)
  - 실제 컴파일 오류 0건. 로그에서 `error` 문자열로 잡힌 53곳은 모두 소스 안의 printf 문구임
  - 산출물 `kernel.development.sweet` (Mach-O arm64, 16.7 MB, SHA256 일치)
- **우리가 빌드한 커널을 QEMU에서 shim으로 부팅 ✅** (`docs/m5b1-qemu-ours-060.png`): 도구는 `45263be`의 `mkadt.py --qemu`와 `mkpayload.py`. upstream 아티팩트와 같은 지점(`Waiting on ... Apple_HFS`)까지 진행함. `iBoot Stage 2 version: sweet-shim` 표시
- **M5b-1 완료:** Xcode 15 없이도 xnu-8796 + sweet 패치를 빌드하는 파이프라인이 동작함. 다음은 M5b-2 (MARBLE config 패치 `1001~`, marble ADT)

### 2026-11-21 — M5b-2 패치와 marble ADT (CI 빌드 대기)

ios-sweet 패치를 적용한 트리(`xnu-8796.141.3` + 0001–0081 + 1000)를 읽어서 SWEET 커널이 sweet 하드웨어를 가정하는 곳을 정리함:

| 가정 | 위치 | marble에서 생기는 문제 | 대응 |
|---|---|---|---|
| FB `0x9c000000` | start.s stage-0 표시와 부트스트랩 블록, sweet_early.c, arm_vm_init 별칭 | MPSS/ADSP carve-out에 쓰게 됨 → 첫 명령부터 abort 가능 | **1001** `SWEET_FB_PHYS` (marble `0xb8000000`) |
| `GICR_PE_SIZE` 0x20000 고정 | pe_fiq.c `find_gicr_pe_base` | Gunyah vGIC는 0x40000 간격 | **1002** VLPIS 또는 ADT `redistributor-stride` |
| `CNTP_CTL_EL0` 쓰기 | machine_routines.c `_enable_virtual_timer` | Gunyah UNDEF → 모든 코어가 패닉 | **1003** SWEET에서 생략 |
| SM7150 고정 MMIO | sweet_keys/touch/spmi/rpmh/usb.c | stage-2 fault 가능 | `sweettouch=0 sweetkeys=0`. 배터리와 USB는 기본으로 꺼져 있음 |
| UFS `/sweet-ufs` | sweet_ufs.c | (컨트롤러는 같은 주소, UFS 3.1) | ADT에서 노드를 빼서 비활성. 나중에 따로 시험 |
| GIC 2-security | SWEET.h 주석 | Gunyah는 1-security | CTLR `0x13`, IGROUPR0 all-1로 M3에서 동작 확인 → 변경 없음 |
| CPU MPIDR Aff1 | SweetCPU.cpp | marble도 `0x000–0x700` | 변경 없음 |

- 부트스트랩 매핑: 16K granule에서 L1 엔트리 하나는 64 GiB를 덮음. RAM(`0x840000000`)과 FB(`0xb8000000`)가 모두 L1 index 0이므로 start.s의 "같은 V=P L2 테이블" 가정이 그대로 성립함
- `tools/mkadt_marble.py`: ios-sweet `mkadt.py`의 상수를 marble 값으로 바꾸고 트리를 조정함 (GIC stride, compatible, `sweet-ufs` 제거). `--qemu`는 RAM `0x100000000`/4G, GICv3 기본값을 씀
- CI: matrix `sweet` / `marble` (`SWEET_BOARD_FLAGS=-DSWEET_BOARD_MARBLE`)
- **CI run 44870826985 ✅:** sweet 6분 19초, marble 7분 1초. 두 보드 모두 패치 1000–1003이 적용됐고 오류 0건. marble 빌드에 `-DSWEET_BOARD_MARBLE` 반영됨
  - 디스어셈블로 확인: `start_first_cpu` 부근의 FB 상수가 sweet는 `movk #0x9c00, lsl #16`, marble은 `movk #0xb800, lsl #16`
- **QEMU:**
  - sweet 커널(1002/1003 포함, sweet `--qemu` ADT): 예전과 같은 지점(루트 대기)까지 진행 → 회귀 없음
  - **marble 커널**(`mkadt_marble.py --qemu`, `QEMU_FB_BASE=0xb8000000`, `-m 8G`, RAM `0x100000000`): `SWEET FB: AppleCLCD 1080x2400 stride 4320 at 0xb8000000`, CPU0 SGI1 OK, 루트 대기까지 진행 ✅ (`docs/m5b2-qemu-marble-045.png`)
- 폰 이미지: `make xnu XNU_KERNEL=<marble kernel>` → `shim/out/marble/marble-shim-xnu-v4.img` (16.8 MB)
  - payload `SWEETXNU`, 세그먼트 10개, `phys_base 0x840000000`, `mem 0x13ff00000`
  - cmdline `debug=0xc serial=3 cpus=1 keepsyms=1 sweettouch=0 sweetkeys=0`

### 2026-11-21 — M5b-2 실기기 #1: XNU 실행, GIC 접근에서 panic

- shim 페이지 5: payload `0xB70161F3`(initrd +0xC181F3) `SWEETXNU`, 세그먼트 10개를 `0x841004000~`에 복사 (987 ms). ADT `0x8424D8000`, boot_args `0x8424DC000`, `JUMP TO 0x841480488` ✅
- **XNU가 폰에서 실행됨:** MMU on, sweet_early 콘솔(`0xb8000000`)에 panic 화면 출력. 커널 진입, 부트스트랩 매핑, FB 별칭은 모두 동작함
- panic: `Kernel data abort at pc _pe_init_fiq+0x254`, `esr 0x96000010` (현재 EL 데이터 abort, DFSC 0x10 = synchronous external abort), `far 0xfffffe000d604080`. 이후 nested panic 5회 → stall
  - `find_gicr_pe_base`는 성공 (x19 = 재분배기 0, 1002의 stride 동작). WAKER 처리도 통과
  - 실패한 명령: `str w9, [x8, #0x80]!` = `GICR_IGROUPR0`(SGI 프레임 +0x10080)에 쓰는 **pre-index writeback store**
  - **원인 (추정, 근거 강함):** Gunyah는 GIC 접근을 stage-2에서 트랩해 에뮬레이션함. writeback/pair 형식은 `ESR_EL2.ISV=0`이라 하이퍼바이저가 해독하지 못하고 external abort를 주입함 (KVM과 같은 제약). M3의 shim은 같은 레지스터를 단순 store로 썼기 때문에 성공함
- **수정 1004:** `pe_fiq.c`의 `_gic_read32/_gic_read64/_gic_write32`를 단순 `ldr`/`str` 인라인 asm으로 바꿈 (Linux `__raw_*`와 같은 방식)

### 2026-11-21 — 로컬 빌드 (Xcode 27 beta) ✅

- `tools/xnu-local.sh [marble|sweet] [--quick]`: CI와 같은 레시피를 `build-local/dxb-<board>/`(gitignore)에서 실행함
  - KDK 13.5(22G74)는 dortania 미러에서 받아 SHA256을 확인함 (659 MB). `pkgutil --expand-full`로 sudo 없이 `build-local/KDK_13.5_22G74.kdk`에 풀고 `KDKROOT`로 지정
- **Xcode 27.0 beta (27A5194q)로 전체 빌드 성공: 8분 14초, 컴파일 오류 0건**
  - 1000–1004 패치 모두 적용됨. 1000(iig 호환)이 Xcode 27에서도 충분함
  - 커널 16,687,352 B (CI의 Xcode 16.4 빌드는 16,687,776 B)
  - QEMU marble 레이아웃에서 CI 커널과 같은 지점(루트 대기)까지 부팅됨
- `--quick`: 그 사이 추가된 marble 패치만 적용하고 커널 make만 다시 실행함
  - build.sh의 "kernel.development가 이미 있으면 건너뜀" 조건을 끄도록 처리함
  - `pe_fiq.c` 하나를 바꾼 뒤 **12.2초**에 끝남 (CI는 약 10분)
- 앞으로의 흐름: 로컬에서 `--quick`으로 반복 → 폰 테스트. CI는 깨끗한 환경의 기준 빌드와 공개 아티팩트 용도로 유지

### 2026-11-21 — M5b-2 실기기 #2 (1004): **XNU가 marble에서 루트 마운트 대기까지 부팅** ✅

- 이미지: CI run 44873021550 marble 커널 + `marble-shim-xnu-v4.img`, cmdline `debug=0xc serial=3 cpus=1 keepsyms=1 sweettouch=0 sweetkeys=0`
- 화면 (sweet_early → fbcon, `0xb8000000`): QEMU와 같은 순서로 진행함
  - `iBoot version: sweet-shim`, platform expert, AMFI, AKS, WDT, IOSurface, HID 버튼/터치(드라이버 비활성 상태로 등록만), BATTERY static fallback
  - `SWEET FB: AppleCLCD 1080x2400 stride 4320 at 0xb8000000`
  - **`SWEET CPU: cpu=0 mpidr=0x0 came alive; SGI1 OK`**, `1/1 CPUs initialized, SGI1 verified` → Gunyah vGIC에서 SGI와 vtimer 인터럽트 경로가 동작함 (1002 stride, 1003 no-CNTP, 1004 ISV-safe MMIO가 함께 효과를 냄)
  - MAC/AMFI/Sandbox, HFS, mbuf(`96 MB total pool`, QEMU는 64 MB → 5 GiB RAM 인식), dlil/ifnet(lo0, gif0, stf0)
  - **`Waiting on <dict>… IOProviderClass IOMedia … Apple_HFS`**: 루트 디바이스 대기. UFS 노드를 빼 두었으므로 예상된 정지점
  - 새로 보인 줄: `Failed to write boot-picker-bringup-reason to NVRAM` (NVRAM이 없어서 생김, 무해)
- 결론: **SM7475 + Gunyah 위에서 XNU 커널 초기화가 끝까지 됨.** 남은 일은 루트 파일시스템과 그 이후 (M5b-3)

### 2026-11-21 — SMP: **8코어 모두 XNU에서 동작** ✅

- 같은 1004 커널에서 cmdline만 `cpus=8`로 바꿈 (`shim/Makefile`의 `XNU_CMDLINE` 기본값도 `cpus=8`로 변경)
- `SWEET CPU: requested=8 selected=8 (limit=8)`
- cpu1–7: `CPU_ON target=0x100…0x700 entry_pa=0x841482000 context=N` → `PSCI CPU_ON rc=0` → `mpidr=0xN00 came alive; SGI1 OK`
- **`SWEET CPU: 8/8 CPUs initialized, SGI1 verified`**, `mcache: 8 CPU(s), 64 bytes CPU cache line size`
- 커널 쪽 추가 변경 없이 성공함. 이유는 다음과 같음:
  - XNU reset vector가 MPIDR `& 0xFFFF`로 CPU 데이터를 찾으므로 MT 비트(24)와 무관함
  - 각 코어의 재분배기는 1002, 타이머 초기화는 1003, GIC 접근은 1004로 처리됨
- 같은 지점(`Waiting on … Apple_HFS`)에서 정지. 이 커널은 A510/A710/X2를 하나의 동질(SMP) 클러스터로 다룸 (P/E 구분 없음)
- 그 외 로그: `Log queues configured: slot count: 64` (CPU 수에 비례), zone map (VM 19G, DATA 25G 등)

### 2026-11-21 — M5b-3a: 램디스크 루트 + PID 1 (QEMU ✅, 폰 실행 중)

- 방식: ios-sweet의 mockfs 경로. 램디스크 자체가 정적 Mach-O(`sweet-init`, 16.6 KB, ad-hoc 서명)이고, XNU가 이것을 `/sbin/launchd`로 실행함. cmdline에 `rd=md0`
  - `mkpayload.py --ramdisk`가 커널 뒤 세그먼트로 붙이고 ADT `/chosen/memory-map RAMDisk`를 추가함 (폰: `0x8424d8000`, `0x8000`)
- `shim/Makefile`: `XNU_RAMDISK=`, `out/sweet-init` (Apple clang `-target arm64-apple-ios16.0` + `mkinit.py`), `make xnu-init XNU_KERNEL=…`
- QEMU (marble 레이아웃, `docs/m5b3-qemu-init-050.png`):
  - `Added memory device md0/rmd0` → `BSD root: md0, major 1, minor 0` → `VM Swap Subsystem is ON`
  - `load_init_program: attempting to load /sbin/launchd` → **`*** SWEET userspace: init running as PID 1 ***`** → `SWEET init: still alive` (5초 간격)
- **폰 ✅:** 8코어(`8/8 CPUs initialized, SGI1 verified`) → `Added memory device md0/rmd0 (01000000/12000000) at 0xFFFFFE00084D8000` → `BSD root: md0, major 1, minor 0` → `VM Swap Subsystem is ON` → `load_init_program: … /sbin/launchd` → **`*** SWEET userspace: init running as PID 1 ***`** → `SWEET init: still alive`가 5초 간격으로 반복됨 (사진 시점에 5회). panic 없음
  - → **SM7475(POCO F5)에서 XNU 위의 첫 유저 공간 프로세스가 동작함.** 다음이 모두 실기기에서 확인됨: exec, ad-hoc 코드 서명 검사, syscall(svc #0x80), devfs `/dev/console`, `select` 타임아웃(= vtimer 기반 스케줄링)

### 2026-11-21 — UFS 읽기 전용 프로브 #1 (shim 페이지 6)

- 이미지: `make CMDLINE="shim.page=6 shim.hold=1"` (`shim/ufs.c`, ios-sweet shim/ufs.c를 가져와 고친 것, SCSI WRITE 없음)
- 레지스터 (ABL이 넘긴 상태):
  - UFSHCI `0x1D84000` **VER 3.0**, CAP `0x1587031F` → NUTRS 32, **64-bit DMA YES**
  - HCE 1, HCS `0x10F` (DP, UTRLRDY, UTMRLRDY, UCRDY 모두 1, UPMCRS=1), IS `0x400`, RSR 1
  - ABL의 UTRL은 `0xFF130000`. 진행 중인 요청 없음 (DBR 0)
- **요청 목록 넘겨받기 성공** (`OUR UTRL AT A800A000, RSR 1`), 명령이 실행되고 응답 UPIU도 돌아옴 (OCS 0)
- **하지만 모든 명령이 SCSI `CHECK CONDITION`(status 2)**: TUR 3회, LUN0–7 READ CAPACITY, LUN0 READ(10) 모두
  - unit attention이라면 첫 명령 뒤에 풀려야 함. 계속 유지되므로 장치가 **NOT READY 상태**일 가능성이 큼 (⚠️ 추정: ABL이 핸드오프 전에 START STOP UNIT으로 장치를 재웠거나, 전원 모드가 바뀌었을 수 있음)
  - 다음: 응답 UPIU의 sense data(key/ASC/ASCQ)를 표시하고, 원인이 NOT READY이면 UFS Device W-LUN(0xD0)에 START STOP UNIT(START=1, power condition ACTIVE)을 보냄. 이 명령은 전원 상태만 바꾸고 데이터는 쓰지 않음

### 2026-11-21 — USB 로그 채널 ✅ (사진 대신 텍스트)

- `shim/usb.c` (ios-sweet XNU `sweet_usb.c`를 가져와 고친 것, MIT): ABL이 켜 둔 DWC3를 soft reset → 이벤트 버퍼, EP0 → QSCRATCH VBUS override → run. polling 방식
  - 장치: vendor 인터페이스 1개 + bulk IN 0x81, `1209:0001 "marble shim log"`. 콘솔이 출력하는 모든 글자를 512 KiB 링 버퍼에 쌓아 전송
- 첫 시도는 `STAGE usb gcc`, `FAR 0x10F004`, `ESR 0x96000010`에서 panic
  - → **SM7475에서는 GCC(USB30_PRIM GDSCR)를 EL1에서 읽을 수 없음** (sweet와 다름). GCC 검사를 빼고 ABL 상태를 신뢰하도록 바꿈
- 두 번째 시도 ✅: `GSNPSID 33313130`(DWC3 3.11a), `DCTL 10F00000`, `DSTS 00D3B824` → `RUNNING, DSTS 00820001` → **`HOST CONNECTED (EVENTS 67 RESETS 1 SETUPS 12)`**. Mac의 `tools/usblog.py`로 전체 로그를 텍스트로 받음
- 자동화:
  - 벤더 요청 `0x40/'R'` → shim이 PSCI reset (`usblog.py --reboot`)
  - `tools/phone-run.sh IMAGE NAME QUIET`: 리셋 → (Android) `adb reboot bootloader` → `fastboot boot` → USB 로그 수신까지 한 번에 처리

### 2026-11-21 — UFS 프로브 #2 (USB 로그, `build-local/logs/ufs-sense.log`) ✅

- TUR ×3: `STATUS 2`인데 **sense data 길이가 0** (응답 UPIU에 sense가 없음)
- **`SSU W-LUN D0 ACTIVE: RC 0`** → 바로 다음 **TUR: RC 0 STATUS 0** ✅
  - → 원인: **ABL이 핸드오프 전에 UFS 장치를 저전력(sleep) 상태로 내림**. START STOP UNIT(power condition ACTIVE)로 깨우면 정상 동작함. 데이터 쓰기는 없음
  - → XNU `sweet_ufs.c`에도 같은 깨우기 단계가 필요함 (sweet에서는 필요 없었음 → marble 패치 대상)
- LUN 용량 (4 KiB 블록):
  - LUN0 61,880,320 블록 = **241,720 MiB (256 GB 모델)**
  - LUN1/2 16 MiB, LUN3 32 MiB, LUN4 2,176 MiB, LUN5 64 MiB
  - LUN6/7 없음 (CHECK CONDITION)
- LUN0 GPT: 파티션 33개 (64 MiB 이상만 표시)

| 이름 | 시작 LBA | 크기 | 내용 |
|---|---|---|---|
| metadata | `0x4000` | 64 MiB | |
| minidump | `0x10A00` | 96 MiB | |
| rawdump | `0x16A00` | 300 MiB | |
| rescue | `0x2EA00` | 128 MiB | |
| **cust** | `0x36A00` | **2,048 MiB** | **EXT4** |
| super | `0xB6A00` | 9,216 MiB | dynamic partitions (Android 시스템) |
| **userdata** | `0x2F6A00` | **229,581 MiB** | OTHER (메타데이터 암호화로 보임 ⚠️) |

- iOS 루트 후보:
  - (a) `userdata`: ios-sweet 방식. 공간은 충분하지만 **Android 데이터가 지워지고**, Android를 다시 쓰려면 포맷이 필요함
  - (b) `cust`: 2 GiB로는 iOS 16 루트 전체(수 GB)에 부족함. 축소한 루트나 시험용으로만 가능
  - (c) GPT를 고쳐 `userdata`를 줄이고 새 파티션을 만드는 방법: 공간 문제는 없지만 파티션 테이블 수정은 위험도가 가장 큼

### 2026-11-21 — cust 백업 (USB 덤프) ✅, UFS 루트 준비

- Android 쪽 확인: `/cust` 마운트 없음, fstab과 init에도 참조 없음 → **포팅 ROM은 cust를 쓰지 않음** (`/dev/block/sda31`)
- `shim.dump=NAME` + `tools/usbdump.py`: shim이 UFS를 깨운 뒤 GPT에서 파티션을 찾아 256 KiB씩 READ(10) → 복사 없이 USB bulk IN으로 전송
- **cust 백업:** 2,147,483,648 B, 읽기 오류 0, 55.6 s (**약 38 MB/s**). ext4 `cust`. SHA-256 `487903af91d2e297a61f9838837f98f94ba0f74ca7de3e0cdf47a3d8c5e5b368` → `build-local/backup/cust-original.img` (저장소에는 넣지 않음)
- shim 이미지가 1 MiB를 넘어 `adr ±1 MiB`를 벗어남 → start.S에서 `adrp`+`:lo12:` 사용
- **XNU 1005:** `sweet_ufs`가 목록을 넘겨받은 뒤 W-LUN 0xD0에 SSU(ACTIVE)를 보냄 (marble만). 로컬 `--quick` 12초
- 시험 루트: 64 MiB HFS+ (journal 없음, `SweetRoot`), `/sbin/launchd` = sweet-init, `/dev`
- `mkadt_marble.py --ufs` (`/sweet-ufs` 유지), `make xnu-ufs UFSROOT=cust` → cmdline `… rd=ufsroot0 ufsroot=cust` (읽기 전용, `ufsrw` 없음)

### 2026-11-21 — M5b-3b: **UFS(cust) 루트로 XNU 부팅 + PID 1** ✅

- cust에 64 MiB HFS+ 시험 루트를 씀 (`fastboot flash cust root.img`). shim 덤프로 검증: 앞 64 MiB가 `root.img`와 일치, 나머지 1,984 MiB는 원본 백업과 일치
- 1차 부팅: `sweet_ufs_rootdev` → `sweet_usb_probe+0x6c`에서 GCC `USB30_PRIM_GDSCR` 읽기 → external abort
  - → XNU 기본 cmdline에 `sweetusb=0` 추가
- 2차 부팅 (`… sweetusb=0 rd=ufsroot0 ufsroot=cust`, 로컬 커널 1000–1005):
  - **`SWEET UFS: START STOP UNIT (ACTIVE) to device W-LUN: 0`** (1005 동작)
  - **`SWEET UFS: "cust" on LUN 0: first block 0x36a00, 2048 MiB, read-only, DMA at 0x844fec000`** → GPT 탐색 정상, **4 GiB 위 DMA 정상** (64-bit addressing)
  - `SWEET KEYS/TOUCH: disabled` → **`BSD root: ufsroot0`** → **`hfs: mounted SweetRoot`** → `root volume is not authenticated (error 25); continuing unsealed`
  - `load_init_program: /sbin/launchd` → **`*** SWEET userspace: init running as PID 1 ***`** → heartbeat 반복
- 결론: **marble의 내장 UFS에서 HFS+ 루트를 마운트하고 유저 공간을 실행함.** 저장장치 경로 확보 (쓰기는 아직 시험 안 함)

### 2026-11-21 — XNU USB 라이브 로그 ✅ (patch 1006, `build-local/logs/xnu-usblog-1.log`)

- XNU 기본 cmdline `sweetusb=3`: shim이 핸드오프 직전 USB를 끊고, XNU가 `IOFindBSDRoot` 앞에서 같은 DWC3를 다시 올려 "marble xnu log"로 재접속
- `SESSIONS=2 tools/phone-run.sh …`: 세션 1 = shim 로그, 세션 2 = XNU 로그. XNU 링 버퍼를 부팅 처음부터 전송 → 첫 줄 `Darwin Kernel Version 22.6.0 … xnu-8796.141.3`부터 UFS SSU, `BSD root: ufsroot0`, PID 1 heartbeat, SMP 샘플까지 텍스트로 수신
- `tools/usblog.py --reboot`이 XNU에서도 동작 (vendor 'R' → PSCI SYSTEM_RESET) → Android 18초 만에 복귀. **사진 없이 완전 무인 사이클 가능**
- 패닉 로그: 다음 항목 (1007)

### 2026-11-21 — XNU 패닉 로그 USB 전송 ✅ (patch 1007, `build-local/logs/xnu-panic-3.log`)

- 패닉 후 `panic_spin_forever()`(그리고 패닉 재부팅 직전)에서 `sweet_usb_panic_flush()`: 패닉한 CPU가 DWC3를 직접 폴링하면서 콘솔 링 나머지 + 패닉 로그 버퍼 텍스트(레지스터, 코어별 PC, 백트레이스)를 전송. 바이너리 stackshot은 제외
- 1차: 콘솔 텍스트만 옴 (백트레이스는 패닉 로그 버퍼에만 있음) → 버퍼 추가. 2차: stackshot 바이너리까지 붙음 → 첫 NUL에서 자름. 3차 정상
- 시험: `sweetusbpanic=5` (호스트 연결 5초 후 강제 패닉) → 패닉 리포트 전체 수신, 이어서 `usblog.py --reboot` → Android 50초 만에 복귀
- debug=0xc에서 패닉 흐름: `panic_spin_shmcon` ("handshake structure not initialized") → `panic_spin_forever` → flush 루프

### 2026-11-21 — 패닉 심볼 변환 + USB 셸 ✅ (patch 1008, 1009, `build-local/logs/msh-1.log`)

- `tools/symbolize.py LOG`: 패닉 리포트의 caller/PC/LR/lr 주소를 `atos`로 함수:줄로 변환 (리턴 주소는 -4). 시험 패닉: `ud_thread (sweet_usb.c:921)` ← `panic` ← `panic_trap_to_debugger` …
- 1008: log 장치에 bulk OUT 추가 → `cons_cinput()` → /dev/console 입력. tty가 에코와 줄 편집을 처리
- `userland/msh.c`: libc/dyld 없는 정적 arm64 셸 (raw syscall, Xcode `ld -static`, ad-hoc 서명). PID 1(/sbin/launchd)로 /dev/console에서 동작. 명령: ls, cat, hd, stat, cd, mkdir, rm, mounts, sysctl, uname, run(posix_spawn), sleep, sync, reboot
- `tools/usbshell.py`: 터미널 raw 모드로 키 입력 전송, 출력 표시 (Ctrl-] 종료). `--run CMD`로 스크립트 실행
- 폰 (램디스크 루트 `make xnu XNU_RAMDISK=../userland/out/msh`): `help`, `ls /dev`, `mounts` (mockfs /, devfs /dev), `uname`, `sysctl hw.ncpu` = 8 모두 USB로 왕복
- `reboot` 1차: "MACH Reboot"에서 멈춤 (marble엔 SoC 리셋 드라이버 없음) → 1009: PSCI SYSTEM_RESET 폴백 → Android 48초 만에 복귀
- `tools/mkroot.sh INIT`: HFS+ 시험 루트 생성 (`make -C userland root`는 msh를 launchd로)

### 2026-11-21 — msh 루트를 cust에 플래시, UFS HFS 루트에서 USB 셸 ✅ (patch 1010, `build-local/logs/msh-ufs-2.log`)

- `fastboot flash cust root.img` (64 MiB, sha256 742ea269…): cust 앞 64 MiB만 바뀜. 원본은 `build-local/backup/cust-original.img`
- `make xnu-ufs` 부팅 → msh가 PID 1: `mounts` = `root_device on / (hfs, 64 MiB, 62 MiB free)`, `ls /` (dev, sbin, HFS+ private), `cd`/`pwd` 정상 (`marble:/sbin#`), `mkdir /tmp` → EROFS (읽기 전용 마운트)
- `hd /dev/rufsroot0` 1차: 패닉 → `symbolize.py`로 바로 원인 확인: `memcpy` ← `sweet_ufs_strategy (sweet_ufs.c:460)` ← `physio` ← `read`. raw 장치 버퍼가 사용자 주소인데 커널 memcpy → 1010 (copyout/copyin)
- 2차: `0x400`에 HFS+ 볼륨 헤더 `H+`, `0x4000000`(64 MiB 뒤)은 원래 cust 데이터. `reboot` → Android 48초 복귀
- 이제 폰 디버깅 사이클: 빌드 → `phone-run.sh` → `usbshell.py` (명령/로그) → 패닉 시 `symbolize.py` → `reboot`. 사진 불필요

### 2026-11-22 — iOS 16.7.16 (iPhone10,3, 20H392) 루트 크기 실측

- super 여유 공간: `lpdump` 기준 약 8 MiB (포팅롬이 9,216 MiB를 거의 다 씀) → iOS 루트 후보에서 제외
- IPSW 6.17 GB (`build-local/ipsw/`, 저장소 밖). BuildManifest d22ap Erase: `MinimumSystemPartition` 5,374 MB
- iOS 16은 dyld 공유 캐시가 루트 밖 **Cryptex1 SystemOS** 볼륨에 있음 (`dyld_shared_cache_arm64` + 서브캐시 43개, arm64 = A11용)

| 볼륨 | DMG | 컨테이너 | 사용 (APFS 압축 상태) | 논리 크기 |
|---|---|---|---|---|
| OS 루트 | 087-86698-044 | 5.25 GiB | **4.90 GiB** | 7.50 GiB |
| Cryptex1 SystemOS | 087-86593-047 | 2.55 GiB | **2.45 GiB** | 3.13 GiB |
| Cryptex1 AppOS | 087-86715-047 | 10 MiB | — | — |

- 루트 내역: PrivateFrameworks 1.85 GiB, LinguisticData 616 MiB, Frameworks 408 MiB, Fonts 350 MiB, PreinstalledAssetsV2 338 MiB, usr 352 MiB (standalone 166 MiB), private 306 MiB, Applications 128 MiB (143개)
- 결론: 공유 캐시만 2.45 GiB라 **cust(2 GiB)에는 셸 수준 유저랜드도 안 들어감**. 압축 유지 시 약 7.4 GiB, 압축 없이 약 10.6 GiB + /private/var 데이터 영역 필요 → 새 파티션 16~32 GiB 권장

### 2026-11-22 — iOS 16.7.16 루트를 `ios` 파티션에, msh가 그 위에서 PID 1 ✅ (`build-local/logs/ios-1.log`, `ios-2.log`)

- 이미지: 32 GiB 대소문자 구분 Journaled HFS+ (`tools/mkiosroot_mac.py`로 정리, sudo 없이 Mac에서)
  - 소유자: DMG를 owners on으로 붙여 uid/gid/mode 321,209개 기록 → owners off로 붙여 복사 → 폰에서 msh `apply`로 복원
  - ditto가 APFS 압축을 유지함 (16만 7천 개) → SWEET 커널은 못 풂 → `afscexpand`로 전부 해제, 사용 11 GiB
  - `/.file`(모드 000, 읽기 불가)은 빈 파일로 다시 만듦. 공유 캐시 44개 하드링크, Cryptex 전용 파일 19개, logd 저장소, keybag (ios-sweet mkiosroot.sh와 같음)
  - init: msh를 `/usr/appleinternal/sbin/launchd.development`에 (DEVELOPMENT 커널이 `/sbin/launchd`보다 먼저 시도). `/sbin/launchd`는 원본 그대로
- `tools/img2simg.py` (FILL/RAW, 왕복 sha256 검증) → `fastboot flash ios` 19 GiB, 8분 39초
- 부팅 (`rd=ufsroot0 ufsroot=ios ufsrw=1`): `root_device on / (hfs, 32768 MiB, 21145 MiB free)`, msh 동작
- `mountrw` 1차 EFAULT: HFS는 VFSLOCALARGS라 data의 첫 포인터(fspec)를 읽음 → `hfs_mount_args`(fspec `/dev/ufsroot0`, 나머지 VNOVAL) 전달로 수정. msh만 바꾼 이미지는 `tools/simgdiff.py`로 바뀐 91블록(364 KiB)만 플래시 (DONT_CARE)
- 2차: `/ is read-write` → **`apply: 321243 entries, 0 errors`** → `/private/var/mobile` 501:501, `/private/var/db/diagnostics` 272:272, `/bin/ps` 0:0
- ⚠️ **sweetlog 겹침:** ios-sweet UFS 드라이버는 `ufsrw=1`이면 파티션 마지막 4,100 KiB에 10초마다 콘솔 로그를 씀. 우리 HFS(32 GiB)는 파티션(32 GiB+1 MiB)의 끝 774블록(약 3 MiB, 예비 볼륨 헤더 포함)과 겹침 → 이 부팅 동안 덮어썼을 수 있음. 발견 즉시 sync·정상 언마운트·재부팅. 기본 cmdline에 `sweetlog=0` 추가. HFS 상태는 아직 검증 안 함 (파티션 덤프 후 `fsck_hfs -n` 필요)

### 2026-11-22 — 루트 v3: ios-sweet 손질 + init 선택, 소유자 재적용 ✅ (`build-local/logs/ios-3.log`)

- `tools/iosroot_tweaks.py`: ios-sweet `sweet-root-tweaks.py`(vendored `third_party/ios-sweet/tools/sweet_root_tweaks.py`)를 sudo 없이 실행. chown/chmod는 기록 → manifest에 65개 추가 (기존 IPSW 파일은 원래 소유자 유지, 새 파일은 스크립트가 지정한 소유자)
  - launchd.plist `_PanicOnCrash` 끔·CommCenter 제거, containers, Setup/마이그레이션 건너뛰기, VirtualAudio 비활성, MediaToolbox recorder 끔, SpringBoard watchdog 끔
- msh → `/usr/appleinternal/sbin/launchd.msh`: boot-arg `launchdsuffix=msh`일 때만. 없으면 커널이 `/sbin/launchd` 실행
- 전체 재플래시 (26/26, 520 s; sweetlog가 덮어썼을 수 있는 끝부분도 새로). 플래시 직후 `fastboot boot`가 멈춘 것처럼 보였지만 결국 부팅됨
- msh (`ios-msh.img`: `ufsrw=1 rootrw=1 launchdsuffix=msh sweetlog=0`): `apply` 321,308개, 오류 48개 = 옮긴 VirtualAudio 원래 경로 + 없어진 launchd.development (예상대로)
- 다음: `ios-launchd.img` (ios-sweet boot-args: `unentitled_ios_sim_launch=1 ignition_level=1 wdt_test=no_user_checkin launchd_unsecure_cache=1 wdt=-1 -noprogress`, 이미지는 `/sbin/launchd`) 부팅 + USB 로그


### 2026-11-22 — Apple `/sbin/launchd` 부팅 → SpringBoard 실행 ✅ (`build-local/logs/launchd-1.log`)

- `ios-launchd.img` (ios-sweet boot-args, `sweetlog=0`). HFS 저널 재생 후 `hfs: mounted iOSRoot`, `root volume is not authenticated (error 25); continuing unsealed`
- `load_init_program: /sbin/launchd` → `Early boot complete. Continuing system boot.`
- 초기 작업: mount_hfs, seputil, keybagd, usermanagerd(페르소나 세션), launchd_cache_loader 등 → 데몬 약 100개 exec (logd, configd, amfid, runningboardd, lockdownd, ...)
- **SpringBoard 실행** (스레드 샘플상 대기 중), **backboardd**: SweetHIDTouch/Buttons 열기 성공, `IOMobileFramebuffer`/AppleCLCD 열기 + SWEET FB 셀렉터 57/15/22 OK
- 막힌 곳: backboardd가 `IOAcceleratorES`(GPU)를 계속 찾음 → 0개 (수백 번 재시도). 렌더러가 없어 화면 합성 단계로 못 넘어감 → **다음 목표 = GPU(IOAcceleratorES) 경로**
- 반복 크래시(무해, 나중에): fairplayd.H2, bluetoothd 재시작 루프 (각 55회 / 10분)
- 참고: 재시작 루프 때문에 usblog `--quiet-secs`가 끝나지 않음 → 수동 중지. host python은 `build-local/venv/bin/python` 사용 (시스템 python에 pyusb 없음)

### 2026-11-22 — 하드웨어 버튼 (XNU 1017) ✅ (`build-local/logs/keys-2.log`)

- ios-sweet `sweet_keys.c`(SPMI PMIC arbiter v5, 읽기 전용 폴링)에 marble 분기: **arbiter v7** (ukee DT `spmi0_bus`: cnfg `0xc42d000`, core `0xc400000`, obsrvr `0xc440000`; Linux spmi-pmic-arb.c v7 — APID 맵 core+0x2000+4n, 소유 테이블 cnfg+4n, 관찰 채널 obsrvr+0x20×apid)
- 키 (marble DTBO): 전원 = PMK8350 SID 0 PON_HLOS `0x1300` RT bit 7, 볼륨 다운 = RESIN bit 6, 볼륨 업 = PM8350 SID 1 GPIO6 `0x8d00` (풀업, 누르면 low)
- 1차: APID 768개 > 예전 상한 512 → "unsupported" → 상한 1024 (v7 최대)
- 결과: `arb=0x70000000 apids=768 pon-apid=407 gpio-apid=434`, GPIO6 입력·enable 확인. 사용자가 세 키를 누름 → `key=0/1/2 down/up` → `SWEET HID: key 0x30 / 0xe9 / 0xea` (전원 / 볼륨 업 / 볼륨 다운) → backboardd 클라이언트 1개로 전달, 전원 키로 화면 켜짐
- 이미지: `make -C shim xnu-ui XNU_CMDLINE="… sweettouch=0 …"` (sweetkeys 기본값 1)

### 2026-11-22 — 터치 계획 (GT9916S, SPI) — 조사 완료, 구현 전

- marble DTBO (`goodix,9916r-spi`, `m16t-touch@0`): **QUP SE4 SPI** (`spi@990000`, QUPv3_0 래퍼 `0x9c0000`, SPI 인터럽트 0x25d), 15 MHz, 핀 gpio16/17/18 (`qup4`) + CS gpio19 (`qup4`), **IRQ gpio21** (falling), **reset gpio20**, 전원 **iovdd = L2C** (1.8 V), **avdd = L9C** (3.3 V 근처), 패널 1080×2400, `goodix_firmware_TM.bin` / `goodix_cfg_group_TM.bin` (Android가 부팅 때 갱신 여부 판단; IC 플래시에 펌웨어가 이미 있을 가능성 높음)
- ios-sweet `sweet_touch.c`는 GENI **I2C** + GT9896 → 그대로 못 씀. 필요한 것 4가지:
  1. **전원**: RPMh로 L2C/L9C 켜기 — ios-sweet `sweet_rpmh.c`(apps RSC, cmd-db 조회, `sweet_rpmh_vreg_enable`)를 marble로 (apps RSC `0x17a00000`, cmd-db `0x80860000`은 GPU 작업에서 이미 파싱 중: `ldoc2`, `ldoc9`)
  2. **QUP SE4**: GCC SE4/래퍼 클럭 + TLMM 핀먹스(gpio16–19 `qup4`, 20 출력, 21 입력). SE 펌웨어(GENI FW)가 이미 SPI로 올라와 있는지 `GENI_FW_REVISION`으로 확인 (클럭 켠 뒤에만 접근)
  3. **GENI SPI 드라이버** (폴링, FIFO 모드): Linux `spi-geni-qcom.c` 참고
  4. **Goodix BRL 프로토콜**: reset 시퀀스, 이벤트 레지스터 읽기(좌표/손가락 수), 인터럽트(gpio21) 대신 폴링부터 → `sweet_hid_touch()`로 전달 (SweetHIDTouch는 이미 backboardd에 열려 있음)

### 2026-11-22 — 터치 1단계 (XNU 1018): 전원·핀·클럭·SE4까지, SPI는 GPI DMA 필요 ⚠️ (`build-local/logs/touch-1..5.log`)

- `bsd/dev/marble_touch.c` (`sweet_touch_init()`이 marble에선 이것을 호출, `sweettouch=0`이면 끔). USB 로그 준비를 기다리고 `@` 체크포인트마다 80 ms
- ✅ **RPMh 전원**: apps RSC DRV2 `0x17a20000` (+TCS `0xd00`), ID `0x20700` = **RSC v2.7** (v3 아님), cmd-db에서 `ldoc2` = `0x42c00`, `ldoc9` = `0x41400` → ACTIVE TCS0로 1800 mV / 3000 mV, HPM, enable — 세 명령 모두 완료 (`0x10101`)
- ✅ **TLMM**: GPIO 타일은 **`0xf100000` + 0x1000×n** (downstream DT의 `0xf000000`은 1 MiB 아래부터라 그 주소로 읽으면 SoC 리셋, touch-1/2). gpio16–21 원래 값 0x1, 설정: 16–18 qup4, 19 qup4 + pull-up, 20 출력(리셋), 21 입력 pull-up
- ✅ **SE4 클럭**: GCC 투표 `0x62008` bits 6/7/8/9/14, SE4 RCG `0x274e4` = XO, SE4 branch `0x274dc` = 0x4220 (켜짐)
- ✅ **SE4 펌웨어**: `GENI_FW_REVISION_RO` = 0x102 (**protocol 1 = SPI**, 이미 올라와 있음), FIFO 16/16 words
- ❌ **FIFO 모드 불가**: `GENI_IF_DISABLE_RO` = 1 (부트 체인이 SE4를 GSI 전용으로 설정). SPI 명령을 넣으면 `GENI_STATUS` 0x41(활성)인 채로 끝나지 않음 (touch-4). Linux처럼 `SE_FIFO_IF_DISABLE`(0x2008)을 지우려 하면 **data abort** (HLOS에서 접근 불가, touch-5)
- → **다음**: QUP GPI DMA (`gpi_dma0` `0x900000`, gpii 12개, ee offset `0x10000`) 드라이버 + **apps SMMU** 스트림 `0x5b6`용 매핑 (kgsl-smmu 때와 같은 방식, Gunyah 아래 apps_smmu 동작 확인 필요). 그 위에서 GENI SPI (GSI 모드: TRE로 config/go/dma 명령) → Goodix Berlin-D 프로토콜(코드는 이미 작성: confirm `0x10000`, 버전 `0x10014`, IC info `0x10070`, 이벤트 폴링)

### 2026-11-22 — 터치 2단계 (XNU 1019): GPI DMA 경로 — 첫 DMA에서 SoC 리셋 ⚠️ (`build-local/logs/gpi-1..4.log`)

- **apps SMMU** (`0x15000000`, 113 SMR / 75 CB, 4 KiB×128 페이지, sCR0 0x220406 = 매칭 안 되는 스트림은 폴트): 부트 체인이 만든 SMR 6개 (0x0e0, 0x4a0, 0x0c0, 0x2800/0x402 디스플레이, 0x000, 0x584/0x11). **GPI 스트림 0x5b6은 등록 안 돼 있음**
- S2CR **bypass**(type 1)로 0x5b6 등록 → 읽어보니 `0x20000` = **type 2 (fault)**: 하이퍼바이저 쪽 SMMU 에뮬레이션이 bypass를 거부 (gpi-2, 첫 DMA에서 멈춤)
- 대신 **stage-1 컨텍스트**: 빈 CB 74, 4 KiB 그래뉼 T0SZ 32, 링·버퍼 32 KiB를 IOVA `0x01000000`에 매핑 → SMR 112 = 0x800005b6, S2CR 0x4a (translate, CB 74), CBAR 0x1f34b, SCTLR 0x67 — **받아들여짐**
- **GPI** (`gpi_dma0` 0x900000, ee offset 0x10000 → Linux처럼 `ee_base = regs − 0x10000`), gpii 2: 인터럽트 마스크, 이벤트 링 ALLOCATE (상태 1) + 컨텍스트, TX/RX 채널 ALLOCATE + 컨텍스트 + scratch (SEID 4, SPI, pair) + START → `tx 0x1020002a rx 0x10200122 ev 0x10110022` (채널 상태 2 = started). SE4는 GPI 모드로 (`DMA_MODE_EN`=1, `GSI_EVENT_EN` 0xf)
- 첫 전송 (Goodix confirm 쓰기 13 B: CONFIG0 `03000004 0 4 00220001` + GO + DMA TRE): RX 도어벨 OK → **TX 도어벨을 치는 순간 SoC 리셋** (폴트 보고 없음, gpi-4). GPI가 SMMU를 거쳐 TRE를 가져오는 첫 DMA에서 하이퍼바이저/보안 쪽이 리셋하는 것으로 보임
- 후보: 우리 CB의 VMID(75)/CBAR 형태가 Gunyah의 HLOS stage-2와 맞지 않음, 또는 이 스트림/메모리에 대한 Gunyah 정책(Android는 커널 arm-smmu가 같은 레지스터를 쓰는데 동작함 → Android의 실제 CB 설정과 비교 필요: Android에서 SMMU 레지스터 덤프는 루트가 필요)
- 기본 부팅은 안전하게: GPI 경로는 `marbletouchgsi=1`일 때만, 아니면 SE4 단계에서 멈춤. 버튼은 그대로 동작 (ui-2)


### 2026-11-22 — 터치 3단계: GPI 리셋 이분 탐색 (`build-local/logs/gpi-5..13.log`, 패치 1021)

- vendor DT 확인: `gpi_dma0` `qcom,gpii-mask = <0x7e>` (HLOS gpii 1–6), `qcom,iommu-dma-addr-pool = <0x100000 0x100000>`, `dma-coherent`. SE4 SPI는 `dmas = <gpi 0/1, SE 4, SPI, 64 TRE, 2>`. QUP0 wrapper는 별도 스트림 `0x5a3`
- 단계별 결과 (모두 apps SMMU CB 74, 스트림 0x5b6):

  | 시험 (boot-arg) | 결과 |
  |---|---|
  | NOOP TRE 하나 (`marbletouchgsi=2`) | **리셋 없음**. 채널이 ERROR 상태로 감, 에러 로그 `0x08006010`. GPI가 SMMU 너머의 TRE를 읽고 판정함 |
  | CONFIG0만 (`=3`) | 리셋 없음, 소비 안 됨 (GO를 기다리는 것으로 보임), 에러 없음 |
  | CONFIG0 + GO(tx) + 4바이트 tx DMA (`=4`) | TX 도어벨 직후 **SoC 리셋** |
  | 같은 것, 완료 이벤트 없이 (`=5`, GPI 메모리 쓰기 없음) | 리셋 |
  | + RPMh BCM `QUP0` 투표 (TCS 완료 확인) | 리셋 |
  | gpii 1 (Android가 쓸 첫 gpii) | 리셋 |
  | SMR에 마스크 (0x5a0/0x1f) 또는 `0x5a3` 추가 SMR | SMR 읽기에서 외부 abort: 하이퍼바이저가 SID 소유권을 검사하는 것으로 보임 (0x5b6 단독만 허용) |

- 정리:
  - TRE fetch(읽기)와 SMMU 컨텍스트는 동작하는 것으로 보임
  - 리셋은 **GO로 SE4가 실제 전송을 시작할 때** 일어남. SE4 클록은 DFS 레벨 0 = XO 19.2 MHz, `geni_se_init` 레지스터는 부트로더가 이미 설정해 둠
  - 남은 후보: 그 시점의 데이터 DMA 경로 (QUP→DDR ICC 투표 `qup-ddr`/`snoc-llcc`), SE↔GPI 바인딩/보안 설정(TZ), 하이퍼바이저 정책
- 다음: Android가 터치를 쓰는 상태의 GPI/SE4/apps SMMU 레지스터를 봐야 함 (루트 필요). 기본 UI 이미지는 그대로 (터치는 SE4에서 멈춤, `marbletouchgsi` 없으면 GPI 경로 안 탐)

### 2026-11-22 — 터치 4단계: 순정 커널 소스와 비교 (`build-local/logs/gpi-14..20.log`, 패치 1022)

- 소스: 샤오미 공개 커널 `MiCode/Xiaomi_Kernel_OpenSource` `marble-s-oss` (msm `drivers/dma/qcom/gpi.c` + `msm_gpi_mmio.h`, `drivers/spi/spi-msm-geni.c`, `drivers/platform/msm/msm-geni-se.c`, `drivers/interconnect/qcom/waipio.c`, `drivers/pinctrl/qcom/pinctrl-cape.h`). 루트 없이 비교
- 순정과 달랐던 점 (고침):
  - **gpii**: SE4 `dmas` 다섯째 인자 2 = static gpii 번호 1 → **gpii 0** (`static-gpii-mask 0x01`). 동적 풀(`0x7e`)이 아님
  - **SE4 모드**: msm `geni_se_init`은 GSI에서도 `SE_GENI_DMA_MODE_EN = 0`, `SE_GSI_EVENT_EN = 0` (부트로더가 남긴 값은 1 / 0xf, 업스트림 `select_gpi_mode`도 1 / 0xf)
  - **버스 투표**: `qup-core`(BCM QUP0) 외에 `qup-ddr` 경로. waipio icc 기준 qhm_qup0 → a2noc → **SN3** (keepalive 아님) → SN0 → SH0 → MC0 → SN3 투표 추가
- 같았던 점: GPI 레지스터 맵·채널/이벤트 링·인터럽트·scratch(pair/proto/seid)·QoS, TRE 형식(CONFIG0/GO/DMA 타입·플래그), 핀 기능(gpio16–19 = qup4 = 함수 1), 클록 투표(m/s AHB, core, core2x, S4). QUP 드라이버들에는 SCM/하이퍼바이저 호출이 없음
- 그래도 GO에서 리셋. 추가 확인:
  - TX 링을 매핑 안 된 IOVA에 두면 CB74가 **변환 폴트를 보고** (FAR 0x140000, SID 0x5b6), 리셋 없음 → 우리 SMMU 컨텍스트가 실제 경로이고, SMMU 폴트는 리셋으로 이어지지 않음
  - **RX 전용 GO**(GPI가 SE4에 TX 데이터를 쓰지 않음)도 리셋. CBAR VMID 3(HLOS)도 리셋 → SE4 엔진이 GO를 실행하는 것 자체가 원인
  - 리셋 후 Android 커맨드라인 `bootinfo.pdreason=0x2` (평소 재부팅은 0x80). GPU CP 리셋(cp-6, SCM 조리개로 해결)과 같은 값 → 보안 쪽(TZ/하이퍼바이저)이 일으킨 리셋으로 보임
- 결론: 소프트웨어 순서는 이제 순정과 같음. 남은 차이는 SE4/QUP의 **하드웨어 상태** (부트로더 이후 Android가 바꾸는 것, 혹은 TZ 쪽 설정) → 터치 동작 중인 Android에서 SE4(0x990000)·GPI gpii 0·apps SMMU CB·GCC S4 레지스터를 읽어 비교해야 함 (루트 필요)

### 2026-11-22 — 터치 5단계: 동작 중인 Android의 레지스터와 비교 (KernelSU, `tools/regdump`, 패치 1023)

- 방법: KernelSU(`boot_a` LKM 패치)로 루트 → `tools/regdump`(읽기 전용 커널 모듈, android12-5.10 트리로 빌드, CRC는 순정 OTA `vendor_dlkm`의 모듈 317개에서 뽑은 `Module.symvers`) → 영역별로 한 번씩 `insmod`, 매번 `sync` (크래시 때 루트 허용 목록이 날아갔음)
  - 주의: SMR 창을 0x1d0으로 읽으면(마지막 SMR 0x1c4 너머) 기기가 재부팅됨. 정확한 길이로는 문제없음
- Android 쪽 결과 (터치 동작 중, `build-local/logs/regdump-*.txt`):
  - GPI: **gpii 0** 사용 확인. 링은 IOVA 0x1f0000–0x1f3000, 전송 다수 완료
  - SE4: `DMA_MODE_EN 1`, `GSI_EVENT_EN 0xf`, `SE_IRQ_EN 0` → 1022의 msm 추정(0/0)은 틀렸음, 원래(업스트림) 값이 맞았음
  - GCC: S4 = 투표 비트 14 (gcc-waipio 확인, 우리와 같음). 스냅샷 때 Android는 S4가 쉬는 중
  - apps SMMU: SMR 5 = 0x5b6 → S2CR 0x305 → **CB 5**: CBAR `0x1f300` (**VMID 0**), ACTLR 3, SCTLR `0x0a5f00e7`(일관성 속성 MEMATTR/MTCFG/SHCFG/RACFG/WACFG, 폴트 시 stall), TCR WB·inner shareable 워크. 래퍼 0x5a3은 SMR 0 → CB 0
- 우리 쪽을 Android와 똑같이 맞춤: SE4 모드, CB(VMID 0, ACTLR, SCTLR 속성, S2CR SHCFG). GO 직전 레지스터 덤프를 나란히 비교 → CONFIG0이 덮어쓰는 값(패킹, 워드 길이, 클록 인덱스/분주)과 남은 전송 상태 말고는 같음
- **그래도 첫 GO 뒤 리셋**: 도어벨 뒤 2초 동안 CPU가 레지스터를 전혀 건드리지 않아도 리셋 → 하드웨어 동작 자체에서 일어남
- 남은 차이 (레지스터로 안 보이는 것):
  - SMR/CB 번호: Android 5/5, 우리 112/74
  - 부팅 경로: Android는 Gunyah 아래 정식 HLOS VM. 우리 XNU는 같은 ABL에서 시작하지만, 하이퍼바이저가 우리 VM에 무엇을 허용하는지(디바이스 S2, QUP 접근)가 다를 수 있음
  - GPU도 SCM 조리개 호출 전에는 같은 종류의 보안 리셋(`pdreason 0x2`)을 냈음

### 2026-11-23 — 터치 6단계: SE4 클록 비교 (`build-local/logs/gpi-21..22.log`, 패치 1029)
- Android 덤프(`regdump-se4`, `regdump-gcc`)와 다른 점은 클록 쪽뿐이었음
  - SE4: Android는 `SE_GENI_CLK_SEL` 6, `M_CLK_CFG` 0x71(분주 7). 우리는 0과 0x11(XO 레벨)
  - S4 RCG: Android `CFG_RCGR` 0x00100000(HW_CLK_CTRL), DFS 현재 레벨 6. 우리 CFG 0x1
  - DFS 레벨: 우리 perf0 = XO(0x1), perf1–5 = GPLL0_EVEN/1(0x2601), **perf6 = GPLL0_EVEN/3(0x605) = 100 MHz**. Android perf0–3 = 0x2601
- 시험(boot-arg, 패치 1029):
  - `marbletouchsrc=6 marbletouchdiv=7`: CONFIG0 = `00060007`로 Android와 같은 클록(약 14 MHz) → **GO에서 리셋** (gpi-21)
  - 그리고 `marbletouchhwctl=1`(RCG CFG bit 20, `cfg 0x100001`) → **리셋** (gpi-22)
- 확인한 것:
  - DT의 SE4는 `qcom,shared_se`/`shared_ee`/`le-vm`이 아님 → LOCK/UNLOCK TRE 필요 없음
  - DTBO 핀(`mi_ts_spi_active`, `mi_ts_cs_active`)은 함수가 같음(qup4). 드라이브 세기만 다름(6/16 mA)
  - 순정 GPI/GENI/SPI 드라이버에는 SCM 호출이 없음
- 결론: 클록, 핀, 레지스터는 다 맞췄는데도 리셋함. 남은 후보는 보이지 않는 보안 설정(TZ xPU, 하이퍼바이저가 우리 VM에 주는 QUP/DMA 권한). 다른 접근이 필요함

### 2026-11-23 — 터치 7단계: GPIO bit-bang SPI로 터치 동작 ✅ (`build-local/logs/touch-bb-4..5.log`, 패치 1030)
- 참고: jebbranch/ios-port-marble (Apache-2.0)의 터치 패치(0089–0092)
  - SE4와 GPI를 아예 쓰지 않음. gpio16–19를 일반 GPIO로 두고 SPI를 직접 흉내 냄
  - 핀 역할은 그쪽이 시험으로 찾은 것: **gpio18 SCLK, gpio17 MOSI, gpio16 MISO, gpio19 CS**
  - 코드는 우리가 새로 작성함
- 구현 (`marble_touch.c`):
  - `bb_xfer`: SPI mode 0, MSB first, 비트마다 `delay(1)`(약 500 kHz)
  - 기본값이 bit-bang. `marbletouchgsi=N`이면 GPI 경로, `marbletouchbb=0`이면 FIFO 경로
- 결과 1: Goodix 응답함
  - confirm 왕복 OK, 펌웨어 BERLIN / 9916R, 터치 데이터 주소 `0x10308`
- 이벤트가 iOS에 안 가던 버그 두 개:
  - 손가락 수는 리포트 **byte 2의 하위 니블**(우리는 상태 byte 0에서 읽고 있었음 → 늘 0)
  - 좌표 단위가 **0.1픽셀**(1080×2400 패널에 10797×23999) → 10으로 나눔
  - 헤더/포인트 체크섬 확인, 손가락이 아닌 접촉(type 1, 3)은 거름, 리포트를 읽은 뒤 4바이트를 지움
- **결과 2**: 잠금화면 쓸어 올리기로 잠금 해제됨(사용자 확인)
- shim 기본 커맨드라인을 `sweettouch=1`로 바꿈

### 2026-11-23 — 터치 8단계: 반응 속도 (패치 1037)
- 이벤트 루프가 IRQ를 8 ms마다 확인했음(터치를 읽기까지 최대 반 프레임 지연). → 2 ms
- bit-bang SPI가 비트마다 `delay(1)`을 두 번 했음(리포트당 약 0.6 ms). → 지연 없앰. TLMM 쓰기마다 DSB가 있어서 클럭은 15 MHz 한도보다 한참 낮음
- 터치 칩 응답 정상. 반응성이 눈에 띄게 좋아짐(사용자)
