# Galaxy A21s 포트(github ElfariaKensington/a21s-ios27)에서 XCover5가 쓸 수 있는 것

조사일 2026-12-03, 커밋 `569629d`. A21s(SM-A217F)는 XCover5와 **같은 Exynos 850(S5E3830)** 이고 PMIC(S2MPU12),
ACPM, GIC, eMMC(DWMMC 0x12100000), USI_CMGP0 SPI, 프레임버퍼(0xfa000000, 2880 stride), GPU(Mali-G52 MP1), Wi-Fi(SCSC
mx140)가 같다. 화면은 720x1600(우리 720x1480), 터치·스피커 앰프·모뎀은 다르다.

**라이선스 주의**: 저장소에 LICENSE 파일이 없다(=모든 권리 보유). 코드는 복사하지 말고 **레지스터 값·순서 같은 사실만** 참고해
우리 말로 다시 쓴다. 패치들은 Scion-Project의 scion-kernel·xnu 위의 diff라서 전체 드라이버를 보려면 그 원본(라이선스 별도 확인)이 필요하다.

## 1. 바로 확인/적용된 것

| 항목 | A21s에서 알게 된 것 | 우리 상태 |
| --- | --- | --- |
| **RAM 상한** | `0x8eb400000–0x8ffffffff`(332 MiB)는 TrustZone/RKP 예약. 여기를 쓰면 SError/멈춤 | 우리 SMP 멈춤(boot10–20)의 원인과 일치. 지금 `xnu_size 0x44000000`(끝 0x8e6800000)은 안전. **0x8eb400000까지는 늘려도 됨**(+~77 MiB) |
| **전원/잠금 버튼** | PMIC 전원 키를 읽지 않음. 볼륨 위(GPA0-7)+아래(GPA1-0) 동시 = 잠금, 4.5초 = PMU SWRESET(0x11863a00=2) | boot35에 같은 방식 적용(5초) |
| 볼륨 키 | GPA0-7 / GPA1-0, active low | 같음(이미 동작) |
| SMP | MPIDR Aff1=코어, Aff2=클러스터, PSCI target `(MPIDR>>8)&0xffff` | cpus=4 동작 중. 8코어 때 참고 |

## 2. 쓸 수 있는 것(순서는 효과 큰 순)

### 2.1 저메모리 뱅크 추가 RAM (총 RAM 1.06 GiB → 약 2 GiB)
A21s는 낮은 뱅크(0x80000000–0xffffffff)에서 예약 영역을 피한 조각 8개(총 1,044 MiB)를 `hakios-extra-ram`으로 더 준다.
예약 영역(sec_debug, seclog 0xc3000000, cp_rmem 0xd0000000 136 MiB, camera, secure 0xbc900000 등)은 XCover5 순정 DT와
거의 같은 배치다. 단, 우리 로더 로그/패닉 영역(0xb0000000~), 트램펄린(0xb0100000), FB(0xfa000000), WLBT 공유메모리는
따로 빼야 한다. **우리 커널(mtk-helio 기반)에는 extra-ram 기능이 없음** → 커널에 여러 메모리 영역을 받는 기능을 넣어야 함(중간 크기 작업).
효과: 메모리 부족(`free 0`, lsd 재시작 등) 완화, 여러 앱 동시 실행.

### 2.2 GPU (Mali-G52 MP1, 0x11500000) — 실기 검증된 켜기 순서
1. CMU_TOP+0x1844 = (v & ~7)|1 (스위치 클럭 /2), CMU_TOP+0x2040 |= bit20|21
2. PMU+0x1d04 비트0이 0이면 PMU+0x1d00 |= 1, 켜질 때까지 대기 → **EL3 DTZPC 복원 `smc(0x82000410, 1, 0x11410204, 0)`이 0을 돌려줘야 함**(안 하면 0x11500000 읽을 때 SError)
3. CMU_G3D(0x11400000): +0x600 |= bit4, +0x1000 = 1, +0x1804 = 3, 게이트 {0x2000,0x2004,0x200c,0x2010,0x2024,0x2028,0x202c} |= 0x300000
4. PMIC BUCK 쓰기 금지(S-Boot가 vdd_gpu를 이미 켜 둠)
5. IRQ: JOB SPI 128(INTID 160), MMU 129, GPU 130
6. **MMU 모드가 S9(G72)와 다름**: AArch64 4K, `AS_TRANSCFG_LO = 0x10001c6`, `AS_MEMATTR = 0x88888888`(LO/HI), TRANSTAB에 모드 비트 없음,
   테이블 디스크립터 `pa|3`, 리프 RW `pa|0x743`, RO `pa|0x7c3`. ID `0x7212`.
- 옛 XCover5 트리(viva-gpu, XC5GPU.cpp)도 G52를 켰었으니 그 코드와 대조. mtk-helio 쪽 `mtk_mali.c`는 MTK용.
- 효과: CoreAnimation을 GPU로 → 지금 10 fps 안팎인 화면이 A21s처럼 60 fps 가능. 단 Mesa/Metal 사용자 공간 작업까지 필요(큰 작업).

### 2.3 Wi-Fi (SCSC mx140 / slsi_wlan)
`scsc-driver/wifi/lx/scsc/lx_mif_3830.c`의 사실: WLBT 블록 7개(MBOX_AP2WLBT, PMU_ALIVE, I3C_APM_PMIC, DBUS/PBUS_BAAW,
WLBT_REMAP, BOOT_CFG), 12 MiB 공유 DRAM을 BAAW로 WLBT 0x80000000에 매핑, **TZPC 설정 SMC `0x82000710`(SMC_CMD_CONN_IF)**,
Maxwell142 KA 패치 57워드, CFG_REQ = SPI 230(INTID 262), 메일박스 IRQ = SPI 54(INTID 86). WPA2/5 GHz/DHCP까지 검증.
- 옛 XCover5 트리는 A50 포트 SCSC 드라이버로 이미 연결·데이터까지 성공(a50wifi2). **새 트리에 옮길 때는 옛 트리 코드가 1순위**,
  A21s는 펌웨어 멈춤·TZPC·인터럽트 처리 비교용.

### 2.4 소리 (ABOX)
ABOX(오디오 블록)는 같은 SoC라 레지스터 순서(PMU/CMU_AUD/SYSREG_AUD/ABOX SFR 0x4000 크기(v2.3)/GPIO_AUD/SysMMU 끄기,
RDMA burst 4, sbank 512, 링 버퍼 abox_rmem 0xE6C00000)를 참고할 수 있다.
- **스피커 앰프는 다름**: A21s = Silicon Mitus SMA1303(I2C 0x1E), **XCover5 = Awinic AW8896 smart PA(I2C 0x34)**(순정 dtbo).
  앰프 드라이버는 새로 써야 함(Linux aw8896 드라이버에서 레지스터 사실만 참고).
- 볼륨 표시가 안 뜨는 문제와 관련 있을 수 있음(오디오 출력 경로가 실제 장치에 붙어야 HUD/볼륨이 의미 있음). 확인 필요.

### 2.5 USB (DWC3) / 모뎀 / 기타
- USB 기기 모드(dwc3 + Exynos USB PHY, ACM 시리얼): 같은 SoC라 참고 가능. 효과: USB로 로그·셸(사진 대신). 중간 작업.
- 모뎀: A21s = Shannon s318ap, cp_rmem 0xd0000000(136 MiB), IPC +0x7000000. XCover5도 cp_rmem 같은 위치. 셀룰러는 큰 작업이라 나중.
- 터치(Himax)·화면 크기·sweetfb 설정은 A21s 전용이라 해당 없음. 우리 NT36525는 이미 동작.

## 3. 추천 순서
1. **RAM 상한 0x8eb400000까지**(쉬움, 로더 상한·board.toml만) → 그다음 **저메모리 extra RAM**(커널 작업)
2. Wi-Fi: 옛 트리 SCSC(A50) 이식 + A21s 사실로 보강
3. 소리: ABOX + AW8896 앰프(볼륨 문제도 같이)
4. GPU: 커널 켜기 순서부터(위 2.2), 그다음 사용자 공간
