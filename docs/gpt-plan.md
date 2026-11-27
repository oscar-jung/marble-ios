# iOS 파티션 추가 계획 (LUN0 GPT: userdata 축소 + `ios` 새 파티션)

목표: Android를 유지하면서 iOS 16 루트용 파티션 32 GiB를 LUN0 끝에 만든다. 부팅은 지금처럼 `fastboot boot`(RAM)이므로 Android는 계속 기본 부팅 → 듀얼부팅.

이 문서는 계획만 담는다. **실제 쓰기(단계 3)는 사용자 확인 후에만** 진행.

## 왜 필요한가 (실측, docs/shim-design.md 2026-11-22)

- iOS 16.7.16 (iPhone10,3): 루트 4.90 GiB + Cryptex SystemOS(dyld 공유 캐시) 2.45 GiB = 약 7.4 GiB (압축 유지), 압축 없이 약 10.6 GiB. 여기에 /private/var 공간 필요
- cust 2 GiB: 공유 캐시도 안 들어감. super: 여유 약 8 MiB

## 현재 LUN0 (단계 1 실측, 2026-11-22, `tools/gpt_marble.py show`)

- 4,096 B 블록 × 61,880,320 = 241,720 MiB
- primary 헤더 LBA 1, 엔트리 LBA 2–3 (**64개 × 128 B**), first usable 6. backup 엔트리 LBA 61,880,315–316, backup 헤더 LBA 61,880,319, last usable 61,880,314
- 두 헤더 CRC, 두 엔트리 배열 CRC(`c67848c5`) 정상, 두 배열 동일, 보호 MBR 정상
- 파티션 33개 사용, **빈 엔트리 31개** → 새 엔트리 추가에 문제 없음. 파티션 사이 빈 공간 없음, 끝에도 없음
- `userdata` (idx 32): LBA 3,107,328 – 61,880,314 (58,772,987 블록, 229,582 MiB)
- **주의:** LUN0에는 부트로더가 읽는 `devinfo`(언락 상태, idx 15), `misc`, `frp`, `keystore`, `metadata`도 있음. GPT가 깨지면 ABL이 devinfo를 못 찾을 수 있으므로 "부트로더는 LUN0 밖이라 안전"이라는 처음 가정은 틀림 → 아래 쓰기 순서와 검증이 중요
- 백업: `build-local/backup/lun0-gpt/gpt-primary.bin` (LBA 0–5, sha256 `7f3a6dd9…`), `gpt-backup.bin` (LBA 61,880,315–319, sha256 `62cfa8ff…`)

## 새 배치 (안, 실측값 기준)

| 파티션 | first LBA | last LBA | 크기 | 비고 |
|---|---|---|---|---|
| userdata (idx 32) | 3,107,328 (그대로) | **53,491,455** | 50,384,128 블록 = 196,813 MiB (192.2 GiB) | last LBA만 바꿈 |
| **ios** (빈 엔트리 idx 33) | **53,491,456** (1 MiB 정렬) | 61,880,314 | 8,388,859 블록 = 32 GiB + 약 1 MiB | 타입 Apple HFS+ `48465300-0000-11AA-AA11-00306543ECAC`, 이름 `ios`, 속성 0 |

- 다른 32개 파티션 엔트리는 바이트 단위로 그대로 둔다 (부트로더/모뎀/persist 등 무관)
- XNU는 `rd=ufsroot0 ufsroot=ios`로 그대로 찾음 (sweet_ufs의 GPT 이름 검색)
- 크기 32 GiB 근거: 루트+캐시 압축 해제 10.6 GiB + /private/var + 여유. 16 GiB도 가능하지만 나중에 늘리기 어려우므로 넉넉히

## 쓰기 방법 비교

| 방법 | 장점 | 단점 |
|---|---|---|
| **A. shim에서 직접 쓰기 (추천)** | 이미 검증된 UFS 경로 + USB 로그. 쓰기 직후 다시 읽어 비교. 같은 방법으로 원래 GPT 복구 가능. 외부 바이너리 없음 | UFS WRITE(10) 코드를 shim에 새로 추가해야 함 (헤더+엔트리 블록, LUN0의 GPT 영역에만 쓰도록 제한) |
| B. `fastboot flash partition:0 gpt_both0.bin` | 코드 불필요 | marble ABL이 지원하는지 불확실, 실패 시 동작이 불투명 |
| C. TWRP/OrangeFox + `sgdisk` (Reddit 듀얼부팅 글들의 방식) | 익숙한 도구 | 서드파티 리커버리 이미지 필요 (출처 신뢰 문제), 확인 수단이 화면뿐 |

## 단계

### 1. 원본 GPT 백업 (읽기 전용, 위험 없음)
- shim에 `shim.dump=gpt` 추가: LUN0의 LBA 0–(1+엔트리 블록)과 마지막 LBA 쪽 backup 엔트리+헤더를 USB로 덤프 (`tools/usbdump.py`)
- `build-local/backup/lun0-gpt-primary.bin`, `lun0-gpt-backup.bin` + SHA-256. 헤더 CRC와 엔트리 CRC를 Python으로 검증
- 정확한 값 확정: 엔트리 수, first/last usable LBA, userdata 끝, 끝에 남는 블록

### 2. 새 GPT 오프라인 생성 + 검증 (위험 없음)
- `tools/mkgpt_marble.py`: 원본을 읽어 userdata `last_lba`만 바꾸고 빈 엔트리 하나에 `ios` 추가 → 엔트리 배열 CRC32, primary/backup 헤더 CRC32 재계산 (backup 헤더는 my/alternate LBA와 엔트리 LBA가 반대)
- 검증: 원본 대비 바뀐 바이트가 userdata 엔트리의 last_lba, 새 엔트리, 두 헤더의 CRC 필드뿐인지 diff로 확인. 겹침/정렬/범위 검사
- 추가 검증: 같은 크기의 희소(sparse) 디스크 이미지에 GPT 영역만 써서 macOS `gpt`/gptfdisk로 읽어 보기

**결과 (2026-11-22):** `tools/gpt_marble.py build` → `build-local/gpt-new/`
- userdata 3,107,328–53,491,455 (196,813 MiB), ios slot 33: 53,491,456–61,880,314 (32,769 MiB), 파티션 GUID는 디스크 GUID에서 uuid5로 고정 (다시 만들어도 같은 바이트)
- 원본 대비 바뀐 바이트: 파일마다 49바이트, 전부 의도한 필드 안 (헤더 CRC 4, 엔트리 CRC 4, userdata last LBA, 새 엔트리 128 중 0이 아닌 부분). 보호 MBR과 LBA 4–5는 동일
- `show`로 재검증 통과, 별도 코드(binascii CRC, 수동 오프셋)로도 재검증: CRC, alt 상호 참조, 겹침 없음, usable 61,880,309 블록 전부 파티션으로 덮임
- sha256: primary `6fb3f0a6…`, backup `3be0eb34…`

### 3. 쓰기 (사용자 확인 필요)
- **전제: Android 데이터 백업** (사진 등, /data 사용 17 GB). userdata는 어차피 초기화됨
- shim `shim.gptwrite=1`: 페이로드에 든 새 GPT를 LUN0에 씀. 순서: backup 엔트리+헤더 → primary 엔트리+헤더 (중간에 끊겨도 한쪽 헤더는 유효). 쓰기 범위는 GPT 블록으로 하드코딩 제한. 쓴 뒤 다시 읽어 비교 결과를 USB로 출력
- 이어서 `fastboot -w` (userdata + metadata 초기화) → Android 첫 부팅 = 공장 초기화 상태
- 확인: Android 정상 부팅, `adb shell df /data` ≈ 197 GiB, `lpdump` 이상 없음. fastboot `getvar partition-size:ios` = 32 GiB

**shim 코드 (2026-11-22, 작성만, 폰에서는 아직 실행 안 함):** `shim/ufs.c` 끝부분
- `WRITE(10)`과 `SYNCHRONIZE CACHE(10)` 추가. 쓰기 경로는 아래 두 개뿐이고, cmdline으로 켜야만 동작
- `shim.writetest=cust`: cust 마지막 블록(64 MiB 시험 루트 밖)을 읽어 두고 → 패턴 쓰기 → 다시 읽어 비교 → 원래 내용 쓰기 → 다시 읽어 비교. 끝나면 블록은 원래 그대로
- `shim.gptwrite=yes|dry` + initrd의 MARBLGPT blob (`tools/gpt_marble.py pack FROM TO`): blob CRC 확인 → 디스크 헤더의 first/last usable·alt가 blob과 일치하는지 → **현재 디스크 GPT가 FROM과 바이트 단위로 같을 때만** 진행 (이미 TO면 "already", 다르면 거부) → 바뀌는 블록만, backup 엔트리 → backup 헤더 → sync → 읽어 비교 → primary 엔트리 → primary 헤더 → sync → 읽어 비교. LBA 0과 GPT 영역 밖은 코드에서 막음. `dry`는 모든 검사 후 쓸 블록 목록만 출력
- 이미지: `make gptwrite GPT_MODE=dry`, `make gptwrite`, `make gptrestore` (TO → FROM, 되돌리기)

**실행 순서 (각각 확인 후):**
1. `make CMDLINE="shim.usb=1 shim.writetest=cust"`: UFS 쓰기 경로 시험 (cust 한 블록, 원복됨)
2. `make gptwrite GPT_MODE=dry`: 읽기만. 쓸 블록 목록 출력
3. Android 데이터 백업 (사용자)
4. `make gptwrite` → 결과 확인 → `fastboot -w` → Android 첫 부팅

**1·2 결과 (2026-11-22, 폰):**
- writetest (`build-local/logs/writetest-1.log`): cust LBA 748,031 — 패턴 쓰기 RC 0, sync RC 0, 읽기 일치 → 원래 내용 쓰기 RC 0, 읽기 일치 → **PASS, 블록 원복**
- dry run (`build-local/logs/gptdry-1.log`): blob OK, 디스크 = 백업과 동일, 쓸 블록 4개: backup LBA 61,880,316(엔트리)·61,880,319(헤더), primary LBA 3(엔트리)·1(헤더). **쓰기 명령 없음**. (바뀌는 엔트리 32·33번은 엔트리 배열 두 번째 블록에 있음: 2단계 diff의 +0x3028/+0x1028과 일치)

**3단계 결과 (2026-11-22, 폰) ✅:**
- `make gptwrite` (`build-local/logs/gptwrite-1.log`): 디스크 = 백업 확인 → backup LBA 61,880,316·61,880,319 → sync → 읽기 일치 → primary LBA 3·1 → sync → 읽기 일치. 블록 4개, 모든 RC 0
- shim 화면에서 전원+볼륨 아래 길게 → fastboot (Android를 옛 userdata로 부팅시키지 않으려고)
- ABL이 새 GPT를 읽음: `partition-size:ios` = 0x8000FB000 (8,388,859 블록), `userdata` = 0x300CD00000 (50,384,128 블록) = 계획값과 정확히 일치
- `fastboot -w`: userdata f2fs 새로 포맷, metadata 지움 → `fastboot reboot` → Android 초기화 상태로 정상 부팅 (사용자 확인)
- 되돌리기용 이미지: `make gptrestore` (새 GPT → 원본, 그 뒤 다시 `fastboot -w`)

### 4. iOS 파티션 채우기 (이후 작업)
- Mac에서 HFS+ 이미지 생성 → IPSW 루트 + Cryptex 내용을 `ditto --hfsCompression`으로 복사 (압축 유지) → Android sparse 이미지로 변환해 `fastboot flash ios` (ABL이 새 GPT를 읽은 뒤)
- 그 전에 XNU 쪽에서 HFS 쓰기 가능 여부(현재 read-only 마운트) 결정

## 되돌리기

- **정상 롤백:** 단계 1 백업을 같은 shim 쓰기 경로로 복원 → `fastboot -w` → 원래 배치의 Android
- **GPT가 깨진 경우:** 부트로더 코드(xbl/abl)는 LUN0 밖이지만 ABL이 읽는 devinfo/misc/frp는 LUN0 GPT로 찾음. 한쪽 헤더가 깨져도 UEFI GPT 처리는 다른 쪽(backup ↔ primary)으로 복구하는 것이 일반적이므로, **언제나 최소 한 벌은 유효하도록** 쓰기 순서를 둠: backup 엔트리 → backup 헤더 → 다시 읽어 검증 → primary 엔트리 → primary 헤더 → 다시 읽어 검증. 두 벌 모두 깨진 상태가 되는 순간이 없음. 기존 엔트리 33개 중 바뀌는 것은 userdata의 last LBA 8바이트뿐이라 devinfo 등의 위치는 그대로
- 그래도 fastboot 진입이 안 되면 shim을 쓸 수 없음 → 이 경우가 유일한 큰 위험
- **최악:** fastboot 진입 불가 시 EDL(9008)뿐인데 Xiaomi는 인증 계정이 필요함 → 이 경우를 피하려고 다른 엔트리를 건드리지 않고, 쓰기 순서와 읽기 검증을 둔다

## 결정이 필요한 것

1. iOS 파티션 크기 (안: 32 GiB)
2. 쓰기 방법 (안: A, shim 직접 쓰기)
3. Android 데이터 백업 시점 (단계 3 직전)

## 복구 (2026-11-27) ✅ (`build-local/logs/gptrestore-dry.log`, `gptrestore-yes.log`)
- **cust**: `fastboot flash cust build-local/backup/cust-original.img` (raw 이미지를 fastboot가 sparse 3조각으로 보냄, 사용자 실행)
- **GPT**: `make gptrestore` dry run은 거부함. 디스크가 `gpt-new`와 바이트 단위로 달랐음
  - 현재 GPT를 덤프해 비교(`build-local/backup/lun0-gpt-before-restore/`): 슬롯 23/24(`vbmeta_system_a/_b`)의 타입 GUID가 서로 바뀌어 있었음. Qualcomm A/B 슬롯 전환 표시(ROM 설치)
  - 복구 대상 `build-local/gpt-restore/`: 원본 GPT + 슬롯 23/24만 현재 값(활성 슬롯 유지). CRC 다시 계산, `gpt_marble.py show` 통과
  - `make gptwrite GPT_FROM=…/lun0-gpt-before-restore GPT_TO=…/gpt-restore`: dry run 통과(블록 4개) → 쓰기, 양쪽 모두 다시 읽어 일치
  - ABL: `partition-size:userdata` = 0x380CDFB000(원래 크기), `ios` 없음
- `fastboot -w` → `fastboot reboot`: Android 초기화 상태로 정상 부팅, 저장 공간 원래 용량(사용자 확인)
- **남은 것**: `boot_a`의 KernelSU 패치(원본 boot 이미지 백업 없음). 부트로더는 언락 상태로 둠
