# iOS 파티션 추가 계획 (LUN0 GPT: userdata 축소 + `ios` 새 파티션)

목표: Android를 유지하면서 iOS 16 루트용 파티션 32 GiB를 LUN0 끝에 만든다. 부팅은 지금처럼 `fastboot boot`(RAM)이므로 Android는 계속 기본 부팅 → 듀얼부팅.

이 문서는 계획만 담는다. **실제 쓰기(단계 3)는 사용자 확인 후에만** 진행.

## 왜 필요한가 (실측, docs/shim-design.md 2026-11-22)

- iOS 16.7.16 (iPhone10,3): 루트 4.90 GiB + Cryptex SystemOS(dyld 공유 캐시) 2.45 GiB = 약 7.4 GiB (압축 유지), 압축 없이 약 10.6 GiB. 여기에 /private/var 공간 필요
- cust 2 GiB: 공유 캐시도 안 들어감. super: 여유 약 8 MiB

## 현재 LUN0 (shim UFS 프로브, M5b)

- 4,096 B 블록 × 61,880,320 = 241,720 MiB
- 파티션 33개. 마지막이 `userdata`: 시작 LBA `0x2F6A00` (3,107,328), 약 229,581 MiB (≈ 58,772,736 블록), f2fs + 메타데이터 암호화
- 끝까지 남는 블록, GPT 헤더 필드(엔트리 수/크기, first/last usable LBA, backup 위치)는 **단계 1에서 정확히 측정** (지금 숫자는 MiB 반올림 표시에서 역산한 값)

## 새 배치 (안)

| 파티션 | 시작 | 크기 | 비고 |
|---|---|---|---|
| userdata | `0x2F6A00` (그대로) | 약 197.6 GiB (−32 GiB) | 끝 LBA만 줄임, 1 MiB 정렬 |
| **ios** (새로) | userdata 끝 + 1 (1 MiB 정렬) | **32 GiB** (8,388,608 블록) | 타입 GUID: Apple HFS+ `48465300-0000-11AA-AA11-00306543ECAC`, 이름 `ios` |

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

### 3. 쓰기 (사용자 확인 필요)
- **전제: Android 데이터 백업** (사진 등, /data 사용 17 GB). userdata는 어차피 초기화됨
- shim `shim.gptwrite=1`: 페이로드에 든 새 GPT를 LUN0에 씀. 순서: backup 엔트리+헤더 → primary 엔트리+헤더 (중간에 끊겨도 한쪽 헤더는 유효). 쓰기 범위는 GPT 블록으로 하드코딩 제한. 쓴 뒤 다시 읽어 비교 결과를 USB로 출력
- 이어서 `fastboot -w` (userdata + metadata 초기화) → Android 첫 부팅 = 공장 초기화 상태
- 확인: Android 정상 부팅, `adb shell df /data` ≈ 197 GiB, `lpdump` 이상 없음. fastboot `getvar partition-size:ios` = 32 GiB

### 4. iOS 파티션 채우기 (이후 작업)
- Mac에서 HFS+ 이미지 생성 → IPSW 루트 + Cryptex 내용을 `ditto --hfsCompression`으로 복사 (압축 유지) → Android sparse 이미지로 변환해 `fastboot flash ios` (ABL이 새 GPT를 읽은 뒤)
- 그 전에 XNU 쪽에서 HFS 쓰기 가능 여부(현재 read-only 마운트) 결정

## 되돌리기

- **정상 롤백:** 단계 1 백업을 같은 shim 쓰기 경로로 복원 → `fastboot -w` → 원래 배치의 Android
- **GPT가 깨진 경우:** 부트로더(xbl/abl)는 LUN0 밖(LUN1/2/4)에 있어서 fastboot 진입과 `fastboot boot`(shim)는 영향을 받지 않을 것으로 보임 → shim으로 백업 복원. 쓰기 전에 이를 확인하는 단계: LUN0 GPT를 건드리지 않은 상태에서 ABL이 LUN0에서 읽는 파티션(misc, devinfo, frp 등의 위치)을 단계 1에서 목록으로 확인
- **최악:** fastboot 진입 불가 시 EDL(9008)뿐인데 Xiaomi는 인증 계정이 필요함 → 이 경우를 피하려고 다른 엔트리를 건드리지 않고, 쓰기 순서와 읽기 검증을 둔다

## 결정이 필요한 것

1. iOS 파티션 크기 (안: 32 GiB)
2. 쓰기 방법 (안: A, shim 직접 쓰기)
3. Android 데이터 백업 시점 (단계 3 직전)
