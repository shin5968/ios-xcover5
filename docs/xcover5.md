# Galaxy XCover5 포팅 (이 트리 = xnu-kernel-mtk-helio 기반)

**이어받는 사람·에이전트는 작업 전에 이 파일을 읽고, 단계가 끝날 때마다 "지금 상태"와 "다음 행동"을 고친다.**
답은 항상 한국어로. 사용자는 Odin으로 플래시하고 화면을 사진·영상으로 찍어 보낸다.

## 무엇을 하는가 (사용자 결정, 2026-11-29)

[oosexgang/xnu-kernel-mtk-helio](https://github.com/oosexgang/xnu-kernel-mtk-helio)(`fa0e15f`)를 **통째로 기반**으로 쓰고,
예전 XCover5 트리(shin5968의 XCover5 저장소, 브랜치 `xcover5`, 이하 "옛 트리")에서 쓸 수 있는 코드를 이 구조로 옮긴다.

- 커널: Apple `xnu-8796.121.2` + `kernel/overlay/`(우리 파일) + `kernel/patches/`(주제별 7개). 옛 트리는 Galaxy S8/sweet 포트 계열
  129개 누적 패치 + `0125-xcover5.patch`였음. 옛 패치는 **가져오지 않는다**: 드라이버 파일만 overlay로 옮긴다.
- 보드는 데이터: `soc/exynos850.toml`(칩), `devices/xcover5/board.toml`(폰). 드라이버는 `hakios_board()`에서 주소를 받고
  `features`에 든 것만 시작한다(`HAKIOS_HAS_*`, `kernel/overlay/bsd/dev/hakios_board.h`).
- mtk-helio의 부팅 사슬(LK 앞의 로더가 Android로 돌아감, ramoops 로그)은 MediaTek 전용 → XCover5는 **S-Boot가 BOOT 파티션의
  우리 로더를 바로 실행**(옛 트리 방식)하는 `[sboot]` 섹션을 새로 둠. Android로 돌아가지 않음.

## 대응표: 옛 트리 → 이 트리

| 부분 | 옛 트리 | 이 트리 | 상태 |
| --- | --- | --- | --- |
| 보드 기술 | 상수가 코드 곳곳 | `soc/exynos850.toml`, `devices/xcover5/` | **완료**(boards.py check 통과) |
| 보드 스키마 | - | `tools/boards.py`: GICv2(`gic_cpu`, `gic_version`), `mpidr` 목록, Exynos 블록, `[sboot]`, XCover5 기능 7개 | **완료** |
| 로더 | `shim/xcover5/`(start.S, loader.c), `tools/mkadt_xcover5.py`, `tools/mkpayload.py`, `tools/xcover5/mkboot.py`, `make-boot.sh` | `loader/sboot/`(start.S, sboot.c, build.sh: 새로 씀, MIT) + mtk-helio `loader/mkpayload.py`(XNUP) + `tools/sboot/mkadt.py`(mtkloader의 build_device_tree를 보드 TOML로) + `tools/sboot/mkboot.py`(옛 트리의 것, 같은 작성자) + `tools/sboot/mkimage.sh` | **완료, 폰 시험 전** |
| 인터럽트 | GIC-400(옛 패치 안) | `osfmk/arm64/gic_v2_irq.c`(새로), `gic_v3_irq.c`의 함수들이 ADT `/arm-io/gic`의 `gic-version = 2`면 v2로 넘김. 코어는 GICv2 인터페이스 비트(banked ITARGETSR0)로 | **완료, 폰 시험 전** |
| CPU | PSCI, 8코어(MPIDR 0x0-0x300, 0x10000-0x10300) | `psci_smp.c` + ADT `cpus`의 reg | 확인 필요 |
| 타이머 | 26 MHz, 물리 타이머 INTID 30(S8에서 가상 타이머는 보조 코어마다 CNTVOFF가 달라 못 씀) | 부팅 인자 `phys_timer=1`: `machine_routines.c`가 CNTPCT/CNTP_*, 사용자 영역 타임베이스는 NONE(커널에 물음), GICv2는 PPI 30 | **완료, 폰 시험 전** |
| 화면 | `SweetFramebuffer.cpp`(S-Boot fb 0xfa000000, 720x1480, 기준 폰 크기로 축소) | `MiniIOMobileFramebuffer.cpp`(boot_args video의 선형 fb, `fbscale`/`fbfit`) | 할 일 (DECON 비디오 모드 = 그냥 쓰면 됨) |
| eMMC | `a5xelte_emmc.c`(DWMMC PIO, DMA는 `xc5dma=1`) + CACHE 읽기 | `bsd/dev/exynos_dwmmc.c`(새로 씀, 사실은 옛 드라이버의 측정): PIO, 512블록/명령, GPT에서 USERDATA, 쓰기는 `emmcwrite=1`만. `mtk_emmc_root()`가 넘김. 기능 `emmc-dwmmc` | **작성, 폰 시험 전** |
| 터치 | `a5xelte_touch.c` XCOVER5 부분(NT36525, SPI 폴링) + 로더의 펌웨어 업로드 | `bsd/dev/exynos_nt36525.c` → `/dev/hakios-touch`(`hakios_input.c`의 `touch_post`), 로더 쪽은 `loader/sboot/` | 작성(boot23, 폰 시험 전) |
| 키 | `a5xelte_keys.c`(ALIVE 핀) | `bsd/dev/exynos_keys.c`, 기능 `keys-xcover5` | 할 일 |
| PMIC/RTC | `tools/xcover5/xc5_pmic.c`(ACPM, RTC 읽기·쓰기, `xc5epoch`) | 거의 그대로 `bsd/dev/exynos_acpm_pmic.c`, 주소는 `acpm_mbox`/`acpm_sram` | 할 일 (쉬움) |
| 배터리 | `SweetBattery`: 고정 100 % | mtk-helio `hakios_battery.c` + `HakiosBattery.cpp`(그대로) + **새 `bsd/dev/exynos_s2mu106.c`**(I2C0, 연료계 0x3b, 충전기 0x3d, 읽기만) | **작성 완료, 빌드·폰 시험 전** |
| GPU | `XC5GPU.cpp`(Panfrost식 커널 반쪽) | mtk-helio `HakiosMali.cpp`는 `mtk_mali_*` 함수(작업 제출·MMU·BO)로 `mtk_mali.c`를 부름 → `exynos_mali.c`가 같은 함수들을 제공(작업·MMU는 `mtk_mali.c`에서, 전원은 XC5GPU의 G3D 순서에서) | 할 일 |
| Metal | y2sios의 Metal 드라이버(드롭 존) | mtk-helio `userland/src/metal`, `tools/mesa` | 할 일 |
| Wi-Fi | `xc5_scsc.c` + A50 `hakios.*`(sta/apple80211/net/wpa) | `xc5_scsc.c`를 mtk-helio의 `hakios_sta.c`/`hakios_apple80211.c`/`hakios_net.c`/`hakios_wpa.c` 위로(같은 계열 코드). 기능 `wifi-scsc` | 할 일 (큼) |
| 사용자 영역 | 기준 폰의 16.7.16(20H392) HFS+ 루트를 USERDATA에, 라이브러리는 CACHE 드롭 존 | **APFS + 16.5(20F66), mtk-helio 그대로(사용자 결정, 2026-11-29, 16.7.16 결정을 바꿈)**: `inject.c` 등이 20F66 공유 캐시 주소를 하드코딩해서. system.apfs를 USERDATA에(Odin sparse, 지금 설치를 지움), root.apfs는 페이로드 램디스크(md1), `/private/var`는 RAM | 진행 중 |
| 빌드 | GitHub Actions macos-15가 옛 패치로 커널 빌드 | `.github/workflows/kernel.yml`(macos-15): theos `iPhoneOS16.5.sdk`(sparse clone) → `kernel/assemble.sh` → `kernel/deps/setup.sh` → `kernel/build.sh -k`, 산출물 `kernel`(Mach-O + build.log) | **완료**(run 46247464839, 약 3분) |

## 단계 (각 단계는 폰에서 확인한 뒤 다음으로)

1. **커널이 빌드된다**: macOS CI 워크플로. 확인: `mach.development.bcm2837` 산출물.
2. **첫 줄**: 로더(`loader/sboot/`) + GICv2 + 화면 콘솔. 확인: 커널 버전 줄이 화면에, `cpus=1`.
3. **8코어, 메모리**: `cpus=8`, `[sboot] xnu_base/xnu_size`(1 GiB, 사용자 결정).
4. **루트**: `emmc-dwmmc`, USERDATA. 확인: launchd 시작.
5. **화면·터치·키**: 잠금화면, 터치로 잠금 해제.
6. **PMIC(RTC)·배터리**: 날짜, 상태 막대의 실제 잔량.
7. **GPU → Metal → Wi-Fi**.

## 지금 상태

- 2026-11-29: 트리 `hakios-xcover5`(옛 트리 옆 폴더)(mtk-helio `fa0e15f`에서 로컬 브랜치 `xcover5-helio`, 원격 `xc5`의 같은 이름 브랜치). 그 브랜치의 `check` CI(make check + kernel/verify.sh) 통과(run 46247221792).
  보드 파일·스키마·기능 이름 추가, `exynos_s2mu106.c` 작성(빌드 목록 `0001-build.patch`와 `hakios_input_init`에 연결).
  `make check` 중 Python 테스트 17개, `tests/run.sh`(C 호스트 테스트) 통과. 커널은 아직 한 번도 안 빌드됨(Darwin 도구 필요).
  - s2mu106 사실(삼성 A21s 커널 GPL에서 읽음, 복사 없음): RVBAT 0x04(mV = raw·1000>>13), RCUR_CC 0x06(2의 보수, mA = raw·1000>>12,
    음수=충전), RSOC 0x08(2의 보수, 0.01 % = raw·10000>>14), 0x1E=0x03·0x1F=0x00이면 모델 있음, 바이트 단위 읽기.
    충전기 STATUS0 0x0E [2:0]=3/5 입력 정상, [7:5]=0xA0/0x60 충전 중, STATUS1 0x0F bit0 완료/bit1 top-off.
    I2C0: 0x13830000(s3c2440), 핀 gpp0-0/1 기능 2(pinctrl_peri 0x139B0000+0x20), 게이트 CMU_PERI+0x203C bit 21(수동 모드일 때만).

- 2026-11-29: **커널 빌드 성공**(kernel CI 46247464839, 2분 55초, 첫 시도). `mach.development.bcm2837` 15,742,200 B,
  SHA256 `ef1dce7e...ddf1cd3`. 안에 `Samsung Galaxy XCover5`/`exynos850` 보드 테이블, `exynos_s2mu106.o`, `HakiosBattery` 있음 확인.
  받기(원격 `xc5` 저장소에서): `gh run download ID -n kernel -D out`. 아직 이걸 부팅할 로더가 없음(2단계).

- 2026-11-29: **2단계 첫 시험 이미지**. 커널 CI 46249653507(GICv2, `phys_timer`, `mtk_uart=0`, 로더·ADT·페이로드 포함).
  - mtk-helio 함정: 모든 kprintf 글자마다 MediaTek UART(0x11002000)를 읽고 씀 → `mtk_uart=0`으로 끔(GenericARMPE.cpp).
  - ADT의 GIC `reg`는 절대 주소(커널은 0x01000000 이상을 주소로 봄).
  - 이미지: `build/images/xc5-helio-boot1.tar`(BOOT만, 기준 `../boot_phone.img`, SHA256 `ef1a4b79...86679f5`),
    인자 `-v debug=0x8 keepsyms=1 cpus=1 phys_timer=1 mtk_uart=0 wdt=-1`. 루트 드라이버가 아직 없으니 기대 최대치는
    "root device를 기다림"까지. 볼 것: 로더 화면(파란 줄, `hakios sboot loader: xcover5`, `EL 0x1`, ramdisk 주소, `zeroing ...
    done`, `starting the kernel`) → 커널 글자(`gic: v2 ... timer PPI 30`은 kprintf라 화면엔 안 나올 수 있음), 멈춘 곳.
  - 되돌리기: 옛 트리의 마지막 이미지(a32mtl2의 console tar)를 Odin AP로. USERDATA는 건드리지 않음.

- **boot1 결과(사진, 2026-11-29): 커널이 루트 찾기까지 감.** 패닉 화면 아래쪽만 찍힘. 백트레이스(사진에서 읽고
  `mach.development.bcm2837` 심볼로 풀이): `kernel_bootstrap_thread → bsd_init → IOFindBSDRoot → IOFindBSDRoot.cold.3 → panic`,
  pid 0 kernel_task, CORE 0. → S-Boot 로더, ADT, GICv2, 물리 타이머(부팅 진행), 화면 콘솔 모두 동작. 루트 드라이버가 없으니
  예상한 정지. 화면 글자가 두 번씩 찍힌 것은 `debug=0x8`(kprintf도 화면으로) 때문으로 판단 → 기본 인자에서 뺌.
  심볼 풀이 도구: 백트레이스 주소를 `nm`처럼 찾는 작은 스크립트(LC_SYMTAB), 다음에 dev 도구로 넣을 것.

- 2026-11-29 boot2: 커널 CI 46251173261(+`exynos_dwmmc.c`). 이미지 `build/images/xc5-helio-boot2.tar`(SHA256 `db378048...46971a2`),
  인자 `-v keepsyms=1 cpus=1 phys_timer=1 mtk_uart=0 wdt=-1 emmc_root=1`(읽기 전용, USERDATA는 안 바뀜). 볼 것:
  `emmc: dwmmc0 at 0x12100000: VERID ... HCON ...`, `emmc: USERDATA at block ..., ... MB, read only; the first 4 MB in .. ms`.
  **예상 정지**: 루트 마운트 실패 — 지금 USERDATA는 옛 트리의 HFS+인데, 이 커널(mtk-helio)에는 HFS가 없고 APFS(읽기 + 제자리 쓰기)만 있음.
- **결정 필요(사용자)**: 루트 파일 시스템. (1) mtk-helio 방식: 16.7.16 시스템을 APFS 이미지로 만들어 USERDATA에(지금 설치를 지움),
  `/private/var`는 RAM(재부팅하면 설정 사라짐). (2) 지금 HFS+ 루트 유지: 옛 트리의 HFS(Apple hfs 소스를 커널에 넣는 패치 계열)를 이 트리로 옮김.

- **APFS 흐름(2026-11-29)**: 시스템 파일은 WSL 리눅스 파일 시스템의 작업 사본 `~/hx/hakios`(이 저장소의 clone, NTFS는 링크·대소문자 때문에 안 됨)에서:
  1. `system/fetch-dl.sh`(로컬 전용, 디스크 이미지 3개만 받기) → `system/fetch.sh`(풀기; WSL에 Ubuntu `7zip` 26.00 설치함).
  2. 우리 프로그램은 커널 CI가 컴파일(`prebuilt-userland`, Apple 파일 없음) → `prebuilt/userland/`에 복사 → `PREBUILT=1 userland/build.sh`
     → `userland/root.apfs`, `userland/system.apfs`.
  3. `tools/sboot/mkuserdata.py userland/system.apfs …userdata.tar`(Odin AP, USERDATA 전부 지움),
     `RAMDISK=userland/root.apfs LOADER=… tools/sboot/mkimage.sh KERNEL ../boot_phone.img OUT.img -v keepsyms=1 cpus=1 phys_timer=1 mtk_uart=0 wdt=-1 rd=md0 emmc_root=1`.

- **boot3 준비(2026-11-29)**: 20F66 받기·풀기(WSL, 약 10분), CI 46252051657 프로그램으로 `PREBUILT=1 userland/build.sh` →
  root.apfs 4 MB, system.apfs 2,476,732,416 B. 커널 CI 46254520402(dwmmc가 장치 크기를 APFS 컨테이너 길이로).
  - `build/images/xc5-helio-userdata1.tar`(Odin AP, USERDATA **지움**, sparse 2.35 GB, SHA256 `6f76788f...46fca69`; 왕복 검증함)
  - `build/images/xc5-helio-boot3v.tar`(화면 콘솔, SHA256 `90f86581...4da825`), `xc5-helio-boot3.tar`(콘솔 없음, 시스템 그림)
  - 인자 `keepsyms=1 cpus=1 phys_timer=1 mtk_uart=0 wdt=-1 rd=md0 emmc_root=1`(+`-v`). 터치·키 드라이버가 아직 없어 잠금 해제는 못 함.
  - 볼 것: `emmc: ... MB of APFS containers at the start of USERDATA`, 루트 마운트, `stage0`, launchd, backboardd/SpringBoard, 화면.

- **boot3v 결과(사진, 2026-11-29): APFS 루트 마운트, stage0·init·libignition 통과(`ignition sequence complete`), `launchd.system` 실행.**
  그다음 dyld가 공유 캐시를 못 붙임: `shared_region: … check_np(…) vm_shared_region_start_address() failed`(첫 프로세스에선 정상인 줄) 뒤
  `Library not loaded: /usr/lib/libSystem.B.dylib … (no such file, no dyld cache)` → pid 1 종료 → panic `initproc failed to start`.
  캐시는 이미지의 `/System/Cryptexes/OS/System/Library/Caches/com.apple.dyld/`에 있음(mtk-helio와 같은 구성, zlib 압축, 64 KB 조각 pagein).
  실패 이유를 말하는 줄(`shared_region: … map(…)`)은 화면 위로 밀려 사진에 없음 → 영상 필요. 후보: eMMC 읽기 오류/데이터, 1 GiB RAM, 캐시 서명 검사.
  - 다음 개선: 커널 로그를 DRAM 영역([sboot] log_kernel)에 남기고 로더가 볼륨 아래 키로 보여 주기(옛 트리의 PREV BOOT LOG).

- **boot3v 영상(20261129_200600) 원인**: `disallowing unsupported code signature page shift: 14` → `unable to create a validated cs_blob object: 85`
  → `dyld cache '(null)' not loaded: code signature registration for shared cache failed`. Apple의 `arm_init.c`는 `memSize > 1 GiB`일 때만
  16 KB 페이지, 아니면 하드웨어 4 KB 페이지. 정확히 1 GiB를 줘서 4 KB가 됐고 캐시의 16 KB 서명이 거부됨(Infinix는 약 4 GB라 문제 없었음).
  조치: `[sboot] xnu_size = 0x5d800000`(MFC 위 상위 뱅크 끝까지, 1.46 GiB). USERDATA는 그대로, BOOT만 다시.

  - 이미지(커널 CI 46255906739): `build/images/xc5-helio-boot4v.tar`(SHA256 `09c295f7...9eee836`), `xc5-helio-boot4.tar`(`5decb2de...4892943`).
    BOOT만 바꾸면 됨(USERDATA는 userdata1 그대로). 볼 것: init의 `run a program through dyld and the shared cache`가 ok, launchd 계속.

- **boot4v 결과(사진, 2026-11-29): 공유 캐시 해결, 시스템이 돈다.** 패닉 없이 부팅 2분+ (`1970-01-01 09:02:26`), launchd가 데몬을
  실행(lsd[27], mediaremoted, analyticsd[35]...). 화면 가운데 부팅 사과 로고(콘솔 위에 그려짐). 줄 대부분은 무해: `failed lookup …
  No such process`(작업 목록에 없는 서비스: mobileactivationd, configd, coremedia.routingcontext, ProximityControl, aggregated.addaily),
  `lsd[27] denied attempt to escape CPU monitor (missing required entitlement)` 반복. 다음: boot4(콘솔 없음)로 화면 확인.
  날짜 1970: RTC(`pmic-s2mpu12`) 아직 안 옮김.

- **boot4 결과(사용자): 사과 로고에서 안 넘어감**(boot4v도 콘솔이 멈춘 뒤 로고). 콘솔 멈춤은 backboardd가 화면을 가져가서일 수 있음
  (정상). mtk-helio 기준은 CPU 4개로 약 85초에 SpringBoard가 그리기 시작(`MiniIOMobileFramebuffer: N frames in … ms`가 5초마다).
  우리는 `cpus=1`, 매 부팅이 첫 부팅(`/private/var`가 RAM). **boot5v**: `cpus=8 fbscale=2`(+`-v`), ADT에 코어 8개(MPIDR 0x0-0x300,
  0x10000-0x10300), 이 커널에서 첫 SMP(GICv2 SGI, PSCI). `build/images/xc5-helio-boot5v.tar`(SHA256 `7fe97fdd...0334036`).
  - 로그를 못 보는 문제는 남음: 화면을 시스템이 가져가면 커널 줄이 안 보임 → 로그 보관(log_kernel 영역 + 로더 뷰어)이 곧 필요.

- **boot5v 결과(사진): `GenericARMCPU: cpu 0~3 (phys id 0x0~0x300) registered`만, `mcache: 8 CPU(s)`, `skip attaching fsw to lo0`에서 멈춤.**
  원인: XNU `ml_get_cpu_number()`가 `phys_id &= MPIDR_AFF1_MASK | MPIDR_AFF0_MASK` → 두 번째 클러스터(0x10000~, Aff2=1)가 cpu0과 같아
  보여 등록 안 됨, 커널은 8개를 기다림. 옛 트리는 Aff2를 Aff0에 접었음(0125). 우선 **boot6v: `cpus=4`**(첫 클러스터, mtk-helio와 같은 수)
  `fbscale=2 -v`, `build/images/xc5-helio-boot6v.tar`(SHA256 `1e3839bc...cc4af95`). 8코어는 나중 과제(MPIDR→코어 번호, start.s의 코어 찾기, PSCI).

- **boot6v 결과(사진): `cpus=4`로 cpu 0~3 등록, `mcache: 4 CPU(s)`, 같은 곳(`skip attaching fsw to lo0`)에서 멈춤**, 이후 아무 줄도
  없음(60초마다의 메모리 보고도 없음 → 커널 전체 정지). 옛 트리 주석: Samsung EL3가 CPU_ON 진입 주소를 32비트로 다룰 수 있어(S8)
  저위 뱅크 트램펄린(0xB0100000: `ldr x1,#8; br x1; .quad entry`)을 썼고, 그걸로 4·8코어 홈 화면까지 감.
  조치(커널 CI 46271105382): `[sboot] smp_trampoline` → ADT `/chosen/psci-entry-trampoline` → `psci_smp.c`가 그 페이지로 CPU_ON.
  **boot7v**: `cpus=4 fbscale=2 -v`, `build/images/xc5-helio-boot7v.tar`(SHA256 `83571e45...29acf6e`).
  볼 것: `psci: cores start through a trampoline at 0xb0100000`, `skip attaching fsw` 다음으로 진행하는지.

- **boot7v 결과(사진): 4코어 동작(트램펄린으로 해결).** 부팅 39초에 backboardd `start window server...`, `StartWindowServer:
  Initializing shader cache path`, HID 시스템 준비, mg_test `main-screen-width 750 / height 1624`(fbscale=2), `main-screen-class = (none)`,
  `ArtworkDeviceSubType = (none)`(볼 것: 화면 등급을 모르면 SpringBoard 배치가 안 될 수 있음). 그 뒤 콘솔 정지(화면 서버가 가져감 추정).
  **boot7**(콘솔 없음, 같은 인자): `build/images/xc5-helio-boot7.tar`.

- **boot7 결과(사용자): 로고도 안 나옴**(콘솔 없이 시작 → 화면에 아무것도). 볼 길이 없어 **로그 보관** 추가(커널 CI 46272976535):
  `bsd/dev/hakios_ramlog.c`가 1초마다 커널 메시지 버퍼를 `/chosen/hakios-ramlog`(= [sboot] log_kernel 0xB0080000, 0x7F000)에
  복사(끝에 `[ramlog: copy N, T s after boot]`), 로더는 **볼륨 아래를 누른 채 시작하면** 그 로그를 보여 줌(최신 페이지부터,
  볼륨 위 = 이전 페이지, 볼륨 아래 = 다음 페이지). 강제 재시작(전원 + 볼륨 아래 7초, 볼륨 아래 계속 누름)이 바로 로그로 이어짐.
  **boot8**: boot7 + 로그 보관, `build/images/xc5-helio-boot8.tar`(SHA256 `a61b00bf...99eb84`).

- **boot8 결과(로그 보관 사진 7쪽): 뷰어 동작.** 마지막 줄 `[ramlog: copy 24, 35 s after boot]` → 35초에 커널 스레드가 더 못 돎.
  그 직전: backboardd[12]가 MiniIOMobileFramebuffer selector 57·15·22·8·28·29·33(일부 not implemented), `minisandbox: request 28`.
  즉 화면 서버가 첫 그림을 준비하는 순간 정지. 그 전은 정상: 4코어 online(트램펄린, GICv2 인터페이스 0x2/0x4/0x8, PPI 30),
  `MiniIOMobileFramebuffer: display 750x1624 on a panel of 720x1480`, eMMC 2361 MB APFS, launchd·SpringBoard·init 점검 프로그램들,
  `!SpringBoard: WallpaperKit takes a wallpaper of any screen class`, `!orientation: kern.hakios.accel says "none"`.
  boot4(cpus=1, fbscale 없음)는 로고를 그렸으므로 둘을 나눠 시험: **boot9a**(`cpus=4`, fbscale 없음, `784e6c4b...1fa8f4`),
  **boot9b**(`cpus=1 fbscale=2`, `e40ca747...19d4ee`).

- **boot9a/9b 결과(로그 보관 사진, 2026-11-30)**:
  - 9a(cpus=4, 1125x2436): 또 32초에 커널 전체 정지(`copy 23, 32 s`), backboardd가 화면을 설정한 직후. → **다중 코어가 원인**.
  - 9b(cpus=1, fbscale=2): 커널은 133초까지 살아 있음(메모리 보고 `free 681 … available 1348`). 하지만 SpringBoard 메인 스레드가 20초 넘게
    응답 없음(`!SpringBoard hang … __ulock_wait … ControlCenterServices … BSCollectionFilter … SpringBoard`, 47 s와 97 s), 그동안 lsd가
    초당 7번 `denied attempt to escape CPU monitor`로 하나뿐인 CPU를 잡음(mtk-helio는 4코어라 무해). → 다중 코어 정지를 먼저 풀어야 함.
  - 조치: **정지 탐지기**(`hakios_ramlog_tick`, gic_v2의 타이머 인터럽트): CPU마다 마지막 타이머 때의 PC/LR/사용자·커널을 적고, 로그 복사가
    3초 넘게 멈추면 printf 없이 로그 영역 끝에 `[stall: …]` + `cpuN: ticks, last … ms ago, pc, lr`을 2초마다 씀. 슬라이드는 같이 적힌
    `hakios_ramlog_init` 주소로 계산.

  - **boot10**(커널 CI 46395942808, 9a와 같은 인자 `cpus=4`): `build/images/xc5-helio-boot10.tar`(SHA256 `0a4ec0e6...5389f4`).
    볼 것: 로그 첫 페이지 끝의 `[stall: …]`와 `cpu0~3:` 줄.

- **boot10 결과(사진)**: 33.69초(PMRD 줄 뒤)에 정지, `[stall]` 줄이 **하나도 없음** → 정지 뒤 4개 CPU 모두 타이머 인터럽트를 못 받음
  (인터럽트를 끈 채 멈춤). 화면 설정 전에 멈춤. idle은 그냥 WFI라 무관. 가설: **SGI 0이 Samsung EL3의 Group 0이라 커널이 보낸
  신호(cpu_signal)가 버려짐** → 응답을 기다리는 코어가 멈추고 다른 코어들이 잠금에 걸림. 옛 트리는 신호에 SGI 1을 썼음(`SGI1 verified`).
  조치: gic_v2가 부팅 때 SGI 0~15를 자기에게 보내 pending 비트로 도달 여부를 보고(Group 0은 RAZ) 처음 두 개를 신호·정지로 씀.
  로그: `gic: v2: SGIs that reach the kernel: 0x…; signal N, stop M`.

  **boot11**(커널 CI 46398202711, `cpus=4`): `build/images/xc5-helio-boot11.tar`(SHA256 `2510950f...c137a781`).

- **boot11 결과(사진)**: `gic: v2: SGIs that reach the kernel: 0x00ff; signal 0, stop 1` → SGI 0~7 모두 도착, SGI 가설은 아님.
  여전히 32초 정지(`copy 43, 32 s`, containermanager의 minisandbox 15/16 직후), `[stall]` 없음(모든 CPU 타이머 인터럽트 없음).
  사용자 요청: 부팅 중 콘솔이 보여 진행/정지를 구분하게. → **화면 오른쪽 위 초 카운터**(ramlog 스레드가 1초마다 부트 프레임버퍼에
  직접 그림, 화면 서버 위에도; `beat=0`이면 끔) + 이미지에 `-v`.

- **감시 코어(watcher)**: 커널이 통째로 멈추면 커널 안에서는 아무것도 못 하므로, 로더가 커널이 안 쓰는 cpu4(MPIDR 0x10000)를 PSCI로
  켜서 로더 안(MMU 꺼짐)에 둠. 1초마다 커널 로그 영역 +4의 복사 횟수를 보고, 3초 넘게 그대로면 cpu0~3의 외부 디버그 레지스터
  (coresight dbg_base 0x16410000 + 0x100000×n: EDPRSR +0x314, EDPCSR +0xA0/+0xAC, EDLAR +0xFB0)로 PC를 4번씩 읽어 로그 끝에
  `[watcher …]`/`cpuN prsr … pc …`로 씀(3초마다, 8번까지). 커널 로그 init 줄에 `hakios_ramlog_init at …`(슬라이드 계산용).
  로더는 정상 부팅 때 커널 로그 헤더를 지움(이전 로그를 멈춘 것으로 오인하지 않게). soc `cpu_debug`, I/O 창 0x17000000까지.

  **boot12v**(커널 CI 46401285278, `-v cpus=4`, 초 카운터 + 감시 코어): `build/images/xc5-helio-boot12v.tar`.

- **boot12v 결과(사진)**: 초 카운터 35에서 멈춤. 콘솔 마지막 줄이 `MiniIOMobileFramebuffer: MobileGestaltHelper[34] selector 28 …`에서
  줄 중간 끊김(selector 8·28은 값만 돌려주는 단순 코드라 원인 아님). 감시 코어: cpu0~3 `prsr 0x281`(전원 켜짐, halt 아님; 첫 회 0x20b),
  PC는 0(EPMAD: Samsung 보안 설정이 외부 PC 샘플링 막음) → PC로는 못 봄. `[stall]` 역시 없음.
  가설: 모든 코어가 WFI에서 깨울 타이머를 못 받음(보조 코어 물리 타이머 PPI 30 미도착?) 또는 인터럽트 끈 채 대기. 가르려고 로그 꼬리 줄에
  코어별 타이머 인터럽트 수·신호(IPI) 수·복사한 코어 번호를 넣음.

  **boot13v**(커널 CI 46402796290, `-v cpus=4`): `build/images/xc5-helio-boot13v.tar`. 볼 것: 로그 마지막 `[ramlog: copy N, T s …, on cpu C;
  timer interrupts a b c d, signals e f g h]` — 보조 코어(b c d)의 타이머 수가 0이면 보조 코어 타이머가 안 들어옴.

- **boot13v 결과(사진)**: 36초 정지 직전 `timer interrupts 768 970 985 658, signals 6449 6898 5577 6102`(cpu0~3) → 보조 코어 타이머·IPI 정상.
  정지 뒤 감시 코어: 네 코어 모두 전원 켜짐·halt 아님, 타이머 처리 없음 → **네 코어가 인터럽트를 끈 채 서로 기다리는 교착**.
  SCHED_HYGIENE의 인터럽트 마스크 시간 검사는 다시 켤 때만 하므로 교착엔 반응 없음.
  조치: `ml_set_interrupts_enabled()`가 코어별로 마지막으로 인터럽트를 끈/켠 호출 위치를 로그 영역 끝 256바이트(`hakios_irqoff`)에 적고,
  감시 코어가 정지 뒤 그 값을 `irq off/on by core` 줄로 옮김(`hakios_ramlog_init` 주소도 함께, 슬라이드 계산용).

  **boot14v**(커널 CI 46404817220, `-v cpus=4`): `build/images/xc5-helio-boot14v.tar`. 커널 Mach-O는 CI 산출물에 있음(심볼 풀이용).

- **boot14v 결과(사진)**: 네 코어 모두 마지막 인터럽트 끔 = `thread_block_reason+0x38`(슬라이드 0, `hakios_ramlog_init` 0xfffffff007472aec),
  마지막 켬 = cpu0 `waitq_assert_wait64+0xc4`, cpu1·2 `lck_mtx_lock_contended+0x5bc`, cpu3 `Call_continuation+0x34`.
  idle 경로는 DAIFClr로 직접 켜서 기록이 안 남음 → **네 코어 모두 정상적으로 idle(WFI)에 들어가 다시 깨어나지 못함**으로 해석.
  가설: EOI 안 된 인터럽트가 남아 실행 우선순위가 0xA0에 걸려 같은 우선순위(타이머·신호)가 막힘. 조치: `cpu_idle()`이 WFI 직전
  `gic_v2_idle_note()`로 GICC_RPR·HPPIR·idle 횟수·처리 중 IAR을 칸 17~24에 적고, 감시 코어가 `cpuN asleep: rpr … hppir … idles … active …`로 씀.

  **boot15v**(커널 CI 46406344883, `-v cpus=4`): `build/images/xc5-helio-boot15v.tar`.

- **boot15v 결과(사진)**: 잠들 때 네 코어 모두 `rpr 0xff hppir 0x3ff active 0`(GIC 깨끗), idles 0xb76~0xc9c. → EOI 가설 틀림.
  정상으로 WFI에 들어갔는데 이후 타이머가 못 깨움. DT의 arch timer `use-clocksource-only`(Samsung은 깨우기용으로 Exynos MCT 사용),
  첫 감시의 `prsr 0x20b/0x28b`(SPD: 코어가 전원이 꺼졌던 적 있음) → **모든 코어가 WFI면 클러스터/코어가 저전력으로 내려가 arch timer로
  못 깨는 것**으로 추정. 시험 **boot16v**: 커널 그대로 + `wfi=0`(XNU 기본 인자: idle에서 WFI 안 함, 바쁜 대기),
  `build/images/xc5-helio-boot16v.tar`. 멈춤이 사라지면 확정 → 정식 해결은 MCT를 깨우는 타이머로 쓰기 또는 PMU 설정.

- **boot16v 결과(사진, `wfi=0`)**: idles 0(한 번도 WFI 안 함)인데 똑같이 35초 정지 → **WFI 가설도 틀림**. 마지막 끔: cpu0·2·3
  `thread_block_reason+0x38`, cpu1 `act_set_debug_assert+0x54`; 마지막 켬: `Call_continuation`, `lck_rw_lock_shared+0x50`,
  `waitq_assert_wait64`, `ipc_mqueue_receive_on_thread_and_unlock+0x208`. → 스케줄러 안(인터럽트 끈 상태)에서 도는 교착.
  XNU 스핀락은 WFE로 기다림(이벤트 스트림 1µs, CNTVCT 기준, 각 코어 설정됨). 패닉이 났는데 화면에 못 쓴 가능성 확인용:
  감시 코어가 첫 정지 보고 때 `pram`(0xB0200000)의 embedded panic header("FUNK")가 있으면 패닉 문자열을 로그에 붙임. 로더는 부팅마다 그 magic을 지움.

  **boot17v**(커널 CI 46408315642, `-v cpus=4`): `build/images/xc5-helio-boot17v.tar`.

- **boot17v 결과(사진)**: pram 패닉 기록 없음(스핀락 시간 초과 패닉 아님). 네 코어 모두 마지막 끔 = `ast_taken_user+0x24c`(사용자 모드로 돌아가는 곳,
  이후 eret으로 인터럽트가 기록 없이 켜짐) → **네 코어가 인터럽트를 켠 채 사용자 코드를 도는데 타이머·신호가 하나도 안 옴**.
  boot16v의 스케줄러 안 정지도 신호를 기다리는 것으로 설명됨. → **GIC가 전달을 통째로 멈춤**으로 추정(GIC를 건드리는 코드는 gic_v2뿐).
  조치: 잠들 때 GICC_CTLR·PMR도 기록, 감시 코어가 GICD_CTLR·TYPER·SPI enable/pending/active(0x100/0x200/0x300 +4..+28) 덤프.

  **boot18v**(커널 CI 46409761770, `-v cpus=4`): `build/images/xc5-helio-boot18v.tar`.

- **boot18v 결과(사진)**: GIC 설정은 멀쩡 — `gicd ctlr 0x1`, 각 코어 `gicc_ctlr 0x1 pmr 0xf0`(NS 보기, 우선순위 0xA0 통과),
  SPI는 enable 0(우리가 쓰는 것 없음), pending 몇 개(비활성이라 무관), active 0. → GIC가 꺼진 게 아님.
  조치: **노크** — 감시 코어가 GICD_SGIR로 cpu0~3에 SGI 3을 보내고, 커널 처리기는 SGI 3을 받으면 끼어든 지점의 PC/LR/사용자 여부를
  칸 32~39에 씀(칸 영역 512바이트로). `cpuN knocked: pc … lr … (user|kernel)` 또는 `did not take the knock`.

  **boot19v**(커널 CI 46411263816, `-v cpus=4`): `build/images/xc5-helio-boot19v.tar`.

- **boot19v 결과(사진)**: 네 코어 모두 **노크(SGI 3)를 못 받음**. 마지막 끔: cpu0 `processor_idle+0x178`, cpu1·3 `ast_taken_user+0x24c`,
  cpu2 `turnstile_update_inheritor_priority_chain+0x44`. → 일부는 사용자 모드로 돌아간 뒤인데도 인터럽트 불가 → 커널 안 교착만으로는 설명 안 됨.
  남은 후보: 코어들이 EL3(보안 펌웨어)에 잡힘(SError→EL3 등; PC 샘플링 금지와 맞음) 또는 4코어 동시 부하 때 전원·클럭 문제.
  RAM 상위(0x8E0000000~) 가설: 예약 메모리 없음, Android도 사용 → 약함.
  경계 찾기(커널 그대로): `build/images/xc5-helio-boot20-cpu2.tar`, `xc5-helio-boot20-cpu3.tar`.
- **boot20 결과(사진 2장, 2026-11-30)**: 2코어·3코어도 정지(초 카운터 약 41·44). 마지막 화면은 4코어 때와 같은 단계
  (backboardd `StartWindowServer`·`[Backlight] Instantiating BrightnessSystem`, `mg_test`, `ps -A`). → 코어 수가 아니라
  **SMP면 이 부팅 단계에서 멈춤**(코어가 적으면 그 단계에 늦게 닿을 뿐). 1코어는 같은 단계를 지나도 멀쩡(boot4v 2분+).
  옛 트리(다른 커널)는 같은 폰에서 4·8코어로 홈 화면까지 갔는데 RAM은 `0x8a2800000` + 1 GiB였음. 지금은 뱅크 끝 `0x900000000`까지
  (1.46 GiB) → 옛 트리가 한 번도 안 쓴 `0x8e2800000~0x900000000`이 시험 대상(순정 DT에 그 영역 예약은 없지만 확인 안 된 차이).
  조치: 로더가 커널 RAM 크기를 ADT `/chosen/dram-size`에서 읽음(`[sboot] xnu_size`가 상한), `mkadt.py --mem`·`mkimage.sh MEM=`.
  로더를 다시 빌드하지 않고 RAM만 줄인 이미지를 만들 수 있음.
  **boot21-mem**(CI 46414449353 로더·커널, `MEM=0x44000000` = 1.06 GiB, 16 KB 페이지 유지, `-v cpus=4`):
  `build/images/xc5-helio-boot21-mem.tar`(SHA256 `60f99a14...324453b`). 로더 화면에 `RAM 0x44000000`.
  60초를 넘기면 상위 RAM이 원인, 똑같이 멈추면 RAM 아님(다음 후보: 커널 쪽 SMP 차이).
- **boot21-mem 결과(사진, 2026-11-30): 4코어로 홈 화면 도달**(위젯, 앱 아이콘, 독; 콘솔 시각 `09:02:10` = 2분+ 계속 동작).
  → **SMP 정지의 원인은 커널 RAM의 위쪽 영역**(`0x8e6800000~0x900000000` 안 어딘가). 1코어에서 안 멈춘 건 그 단계까지 쓰는
  메모리가 적었거나 그 영역 페이지가 덜 쓰여서로 추정. 정확한 나쁜 주소와 이유(보안 영역·TZASC 등)는 아직 모름.
  조치: `[sboot] xnu_size = 0x44000000`(기본값; 로더 상한도 이 값). 더 키우려면 로더를 다시 빌드하고 `MEM=`으로 나눠 찾기.
  **boot22**(콘솔 없음, `cpus=4`, 같은 로더·커널): `build/images/xc5-helio-boot22.tar`(SHA256 `6b80a54e...e3fbdc4`). 볼 것: 홈 화면이 콘솔 없이 깨끗한지.
- **터치(boot23)**: 로더가 NT36525 펌웨어(`research/fw/nt36525_xcover5.bin`, 순정 vendor, 저장소에 안 넣음; `TOUCH_FW=`)를
  USI_CMGP0 SPI로 올리고 돌면 `touchscreen=3`을 붙임(옛 로더와 같은 순서), 커널 `exynos_nt36525.c`가 10 ms마다 이벤트 버퍼를 읽어
  `/dev/hakios-touch`로. CI 46418975096. `build/images/xc5-helio-boot23.tar`(콘솔 없음, SHA256 `f7c2deeb...7c469b6`),
  `xc5-helio-boot23v.tar`(`-v`, `b8a2f2b7...30446f7`), 둘 다 `cpus=4 touch_log=1`. 볼 것: 로더 화면 `touch id 0x256503`, `result 0`,
  `reset state 0xa?`; 커널 `nt36525: chip ...`; 화면을 눌러 잠금 해제·앱 실행.
- **boot23 결과(영상 20261202_182747, 사용자, 2026-12-02)**: 로더 `touch firmware ... result 0x0`(펌웨어 시작 성공), **터치 잘 됨**.
  로고 → 약 128초에 검은 화면 → 다시 로고 → 잠금화면 없이 바로 홈 화면. 화면이 가로로 늘어남(패널 720x1480이 기준 화면보다 옆으로 넓음, fbfit=0).
  검은 화면·두 번째 로고는 SpringBoard/backboardd가 한 번 죽고 다시 뜬 것으로 추정(로그 필요; 그 뒤 잠금화면이 빠진 것도 같은 원인일 수 있음).
  조치: `fbfit=1`이 넓은 패널도 처리(높이 전체, 가운데 683 폭, 좌우 검은 띠 18), 터치도 같은 띠로 좌표 변환. 보드 `[boot] bootargs`에 `fbfit=1`.
  **boot24**(CI 46852857675, `cpus=4 fbfit=1 touch_log=1`): `build/images/xc5-helio-boot24.tar`(SHA256 `531a8262...9add7d696`, 콘솔 없음),
  `xc5-helio-boot24v.tar`(`-v`, `cdba5ad4...9ba38e7`). 볼 것: 비율, 터치 위치, 검은 화면 직전 콘솔(24v 영상).
- **boot24v 결과(영상 20261202_184504, 74초 분량, 카운터 약 180초까지)**: 잠금화면이 안 나오는 원인은
  `inject_sb.c`의 자동 잠금 해제(터치 없는 폰을 위해 부팅 10초 뒤 `unlockUIFromSource:`; 콘솔 `hakios: unlock: asked`).
  boot-arg `autounlock=0`이면 끔 → 보드 `[boot] bootargs`에 추가. 콘솔은 `lsd[33] denied attempt to escape CPU monitor` 도배
  (기존과 같음, 무해), 메모리 줄 `free 0 ... available 780 MB`. 이 영상엔 검은 화면 장면이 없음(아직 로고 단계에서 끝남).
  **boot25**(커널·로더는 boot24와 같음, `+autounlock=0`, `touch_log` 뺌): `build/images/xc5-helio-boot25.tar`(SHA256 `91bcfb54...5f331ec`, 콘솔 없음),
  `xc5-helio-boot25v.tar`(`3ceae48e...5c8770fa`).
- **boot25 결과(사진, 2026-12-02)**: 홈 화면, 검은 화면 건은 사용자가 넘김. 좌우 비율이 안 맞음 — 독 오른쪽 끝이 잘림.
  원인: fbfit=1(넓은 패널) 분기가 그리기 시작 위치만 18 옮기고 `fFillWidth`(프레임을 늘리는 폭)는 720 그대로 → 여전히 가로로 늘어나고
  오른쪽 37열이 잘림. 수정 0903409: `fFillWidth = 683`. 사용자 요청 "옛 프로젝트처럼" = 옛 트리도 683x1480 가운데, 좌우 18·19 검은 띠.
  **boot26**(CI 46856670236, boot25와 같은 인자): `build/images/xc5-helio-boot26.tar`(SHA256 `090a8566...2d709d0f`),
  `xc5-helio-boot26v.tar`(`84d1a078...6cb22ec`).
- **boot26 결과(사진, 2026-12-02)**: 비율은 맞지만(683 폭, 좌우 띠) 사용자: "전 프로젝트는 아이콘이 크고, 위 시계·배터리 위치도 맞았다".
  옛 프로젝트 사진(홈 화면, 4:02)을 재 보면 아이콘·상태 막대가 패널 전체 폭에 맞음 = 1125x2436을 720x1480 전체에 맞춰 늘린 것
  (가로 약 5% 넓음, 잘림·띠 없음; 사용자 확인: 그 사진의 독 아래는 사진이 잘린 것). → `fbfit=0`(기본)으로 되돌림.
  **boot27**(커널 boot26과 같음, `fbfit=0 autounlock=0`): `build/images/xc5-helio-boot27.tar`(SHA256 `e61db8d5...18bebd4eb`).
- **boot27 결과(사진)**: 여전히 작음. 재 보니 아이콘이 화면 폭의 11%(기준 폰은 60/375 = 16%), 위젯 26%(41%) → 레이아웃이 약 562pt 폭.
  원인: `mkadt.py`가 `/chosen/display-scale`을 2로 씀(mtk-helio의 mtkloader와 같은 값) → 1125x2436 픽셀을 562x1218pt로 봄.
  옛 트리는 3. 수정 2164efc: 3. (boot28 결과: 사용자가 다음 단계로 넘어감 = 크기 해결로 봄.)
- **버튼(boot29)**: `exynos_keys.c`(`buttons=3`, 보드 `keys-xcover5`+`pmic-s2mpu12`). 볼륨 위 GPA0-7, 아래 GPA1-0(GPIO, active low),
  전원 키 = S2MPU12 PMIC 블록 `STATUS1`(0x0c) 비트 0(Samsung A21s 커널 s2mpu12-regulator.h의 S2MPU12_STATUS1_PWRON; 눌림=1은 추정)을
  ACPM(옛 xc5_pmic.c 방식)으로 20 ms마다 읽음, XCover 키(GPA0-5)도 전원 키로. 틀리면 `pwrkey_scan=1`로 바뀌는 레지스터 찾기, `pwrkey_reg/bit/low`.
  CI 46861190494. `build/images/xc5-helio-boot29.tar`(SHA256 `3ae7e4d0...55365403`), `xc5-helio-boot29v.tar`(`81a617d8...bad3fe135`), 둘 다 `keylog=1`.
- **boot29 결과(이전 로그 뷰어 사진 2장)**: 볼륨 위/아래 `xc5keys: volume up/down down/up` 정확히 잡힘(45번), 화면 반응 없음 —
  backboardd까지는 HID 소비자 키로 감(inject.c send_button), 오디오 장치가 없어 볼륨 HUD가 안 뜨는 것으로 추정(미확인).
  전원 키 줄은 0번 → STATUS1 비트 0 아님(PMIC 읽기 8817 실패 0, ACPM 정상). **boot30scan**(`pwrkey_scan=1 keylog=1`, 콘솔 없음; 사용자: 옛 프로젝트는 볼륨 키 동작 → 볼륨 경로도 같은 로그에서 확인, HakiosAudio·/dev/hakios-audio는 이미지에 있음):
  전원 키를 몇 번 누른 뒤 재부팅 + 볼륨 아래로 이전 로그 → `xc5keys: pmic RR: AA -> BB` 줄로 레지스터/비트 찾기.
  `build/images/xc5-helio-boot30scan.tar`(SHA256 `3aa46ac1...8c4a530`).
- **boot30scan 결과(이전 로그 20쪽)**: PMIC 블록 0x00-0x0f 중 `01` 비트 4만 약 1초마다 저절로 켜졌다 꺼짐(키와 무관),
  전원 키 5번에 `01: 00 -> 01 -> 00`(비트 0) 한 번뿐. 0x01은 인터럽트 레지스터(INT2, 읽으면 지워지고 ACPM도 읽는 듯)라 믿기 어려움.
  **boot31scan**(CI 46864498961, `pwrkey_scan=2`: 블록 0과 1의 0x00-0x3f, 01 비트 4 제외):
  `build/images/xc5-helio-boot31scan.tar`(SHA256 `bc4d53df...9d51a94`). 볼륨 HUD는 아직 원인 미확인(오디오 쪽 로그 없음). **boot28**(커널 그대로, 인자 boot27과 같음, 기본 fbfit=0): `build/images/xc5-helio-boot28.tar`(SHA256 `b12c14da...ea64f762`).

- **boot31scan 결과**: 전원 키 누름 = PMIC `1.00` 비트 1 + (1초쯤 누르면) `1.0c` 비트 0, 뗌 = `1.00` 비트 0. boot32(그 두 개만 읽음)는 한 번도 못 잡음,
  볼륨 아래는 잡힘. → 스캔처럼 블록 0·1의 0x00-0x3f를 매번 다 읽도록 바꿈(안 읽은 인터럽트 레지스터가 막는 것으로 추정).
  **boot33**(CI 46869211391, `buttons=3 keylog=1`): `build/images/xc5-helio-boot33.tar`.
- **boot33/boot33scan 결과**: 전원 키(PMIC 스캔에 변화 0)도, XCover 키(GPA0-5)도 아무 줄 없음. 볼륨 아래만 잡힘. boot31scan의 `1.00`/`1.0c` 변화는
  USB 충전기 신호였던 것으로 추정(1.0c 비트 4도 같이 바뀜). **boot34scan**(CI 46876193673, `keylog=2 pwrkey_scan=2`): ALIVE GPIO 뱅크
  GPA0-4·GPQ0의 CON/DAT/PUD를 처음 한 번, DAT 변화마다 기록 → XCover 키가 어느 핀인지. `build/images/xc5-helio-boot34scan.tar`.
- **A21s 포트 참고(github ElfariaKensington/a21s-ios27, 같은 Exynos 850)**: 거기도 PMIC 전원 키는 읽지 않음. 로더가 볼륨 위(GPA0-7)·아래(GPA1-0)를
  폴링하고 **두 키 동시 = 잠금 버튼**, 4.5초 유지 = PMU SWRESET(0x11863a00 = 2). 같은 방식 적용(5초). **boot35**(CI 47078505400,
  `buttons=3 keylog=2`, GPIO 뱅크 기록 포함): `build/images/xc5-helio-boot35.tar`.
- **boot35 결과(사용자)**: 볼륨 위+아래 동시 → 화면 안 꺼짐. 즉 backboardd 가상 버튼 서비스(inject.c)의 소비자 키가 시스템에 아무 효과 없음
  (볼륨·잠금 둘 다). 커널 HID 서비스(옛 트리 SweetHIDButtons, 큰 패치) 대신: backboardd가 `com.hakios.press.{lock,volup,voldown}`
  알림도 보내고 SpringBoard(inject_sb.c `hardware_button`)가 `_simulateLockButtonPress` / `SBVolumeControl increaseVolume·decreaseVolume`
  호출. dylib은 작은 이미지(root.apfs, BOOT 안)라 USERDATA 그대로. **boot36**(CI 47080862301, `buttons=3 keylog=1`):
  `build/images/xc5-helio-boot36.tar`. 로그 `hakios: input: button N down, posted …`, `hakios: button: …`.
- **boot36 결과(사용자)**: 처음부터 터치 안 됨. 바뀐 건 작은 이미지의 libhakios(-sb).dylib(버튼 알림 코드)뿐. 비교용 **boot36b**
  = 같은 커널·로더, 버튼 변경 전 dylib(CI 47078505400): `build/images/xc5-helio-boot36b.tar`. boot36 재부팅과 함께 비교.
- **boot36 재부팅 결과(사용자)**: 터치 됨(첫 부팅 실패는 일회성), 볼륨 두 키 5초 재부팅 됨, 볼륨 표시 안 뜸. 로그에 버튼 줄이 없었던 건
  inject(_sb).c의 say()가 표준 오류로 가서. 16.5 캐시에 `SBVolumeControl increaseVolume/decreaseVolume`, `_simulateLockButtonPress` 있음 확인.
  **boot37**(CI 47085782979, `keylog` 뺌): 버튼 줄을 커널 로그로(`!input: button N down, posted …`, `!hakios: button: …`).
  `build/images/xc5-helio-boot37.tar`.
- **boot37 결과(로그)**: backboardd 알림 정상(`!input: button N down, posted …`), 잠금 `lock, a press simulated`, 볼륨은 매번
  `no SBVolumeControl` — 16.5에는 `+[SBVolumeControl sharedInstance]`가 없음. `-[SpringBoard volumeControl]`(ivar `_volumeControl`)로 바꿈.
  **boot38**(CI 47088471017): `build/images/xc5-helio-boot38.tar`.
- **boot38 결과(로그)**: 볼륨 `!hakios: button: volume up/down` 실행됨, 잠금 시뮬레이션도 화면 끔/켬(PMRD display). 그러나 145초에
  누르지 않은 `lock, a press simulated`(앞에 `!input` 없음) → 잠금화면 전에 화면이 꺼져 "로고 뒤 안 뜸". 수정: backboardd가 누름마다
  번호를 알림 state로, SpringBoard는 새 번호만 처리(`ignored` 줄), 탭으로 화면 깨우기용 잠금은 SpringBoard에 안 알림.
  **boot39**(CI 47092964825): `build/images/xc5-helio-boot39.tar`.
- **boot39 결과(로그)**: 버튼 번호·처리는 정상(`#2`~`#37`, `volume up/down` 매번 실행)인데 화면 변화 없음. 146초 잠금 누름(#1)은
  커널 키 드라이버의 PMIC 비트(USB 충전기에 따라 움직임)에서 온 것 → PMIC 전원 키는 기본 끔(`pwrkey_pmic=1`로 켬). 볼륨: 전후 `_effectiveVolume`을
  기록, 안 바뀌면 `AVSystemController setActiveCategoryVolumeTo:`로 직접 설정, `_presentVolumeHUDWithVolume:`로 HUD.
  **boot40**(CI 47095457053): `build/images/xc5-helio-boot40.tar`. 로그 `!hakios: button: volume up by …: A% -> B%`.
- **커널 HID 버튼 서비스(boot41)**: 옛 트리 패치 0058(IOHIDFamily-1915 event/queue/user client, APSL)을 `kernel/overlay/iokit/Kernel/hid/`로,
  버튼 서비스만 `HakiosHIDButtons.cpp`(터치는 userland 그대로). exynos_keys.c가 누름을 이 서비스로(`hidbuttons=0`이면 옛 경로).
  CI 47325171124. `build/images/xc5-helio-boot41.tar`. 로그 `hakios HID: the buttons' event service is up`, `hakios HID: key 0xe9 down (N clients)`.
- **커널 HID 버튼 서비스(boot41)**: 옛 트리 패치 0058(IOHIDFamily-1915 event/queue/user client, APSL)을 `kernel/overlay/iokit/Kernel/hid/`로,
  버튼 서비스만 `HakiosHIDButtons.cpp`(터치는 userland 그대로). exynos_keys.c가 누름을 이 서비스로(`hidbuttons=0`이면 옛 경로).
  CI 47325171124. `build/images/xc5-helio-boot41.tar`. 로그 `hakios HID: the buttons' event service is up`, `hakios HID: key 0xe9 down (N clients)`.
  터치 펌웨어 위치가 바뀜: `ios-xcover5/research/fw/nt36525_xcover5.bin`(바깥 research/는 정리로 지워짐).
- **boot41 결과**: 커널 HID 서비스에 backboardd 연결(`key 0xe9/0xea down/up (1 clients)`), 그러나 볼륨 표시·잠금 모두 반응 없음.
  옛 트리 ADT에는 `/buttons`(button-names volup/voldown/hold, home-button-type 2, opposed-power-vol-buttons 1)가 있었고 새 mkadt.py엔 없음 → 추가.
  **boot42**(커널 boot41과 같음, ADT만): `build/images/xc5-helio-boot42.tar`.
- **boot42 결과**: /buttons 추가해도 볼륨·잠금 반응 없음. 커널 HID 이벤트는 backboardd에 가지만 시스템이 무시. SpringBoard 직접 호출 경로에선
  잠금(`_simulateLockButtonPress`)이 화면을 실제로 끄고 켰음(boot38/39 PMRD). **boot43** = boot42 + `hidbuttons=0`(SpringBoard 경로 +
  볼륨 전후 % 기록): `build/images/xc5-helio-boot43.tar`. 볼 것: `!hakios: button: volume up by …: A% -> B%`.
## 다음 행동

- 저장소: 옛 트리와 같은 공개 저장소(shin5968, 옛 트리의 remote `xc5`)의 **브랜치 `xcover5-helio`**(사용자 결정, 2026-11-29). 옛 브랜치 `xcover5`는 그대로.
- 커널 로그를 [sboot] log_kernel 영역에도 쓰기(재부팅 뒤 읽기, 화면에서 스크롤된 패닉 첫 줄 보기).
- 그다음 4단계: `exynos_dwmmc.c`(eMMC 루트).
