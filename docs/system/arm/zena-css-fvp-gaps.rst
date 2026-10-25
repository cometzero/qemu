Zena CSS FVP 대비 구현 범위와 실행 비교
=======================================

로컬 개발용 ``zena-css`` / ``zena-css-full`` 과 실제 FVP Zena CSS Cfg2를
비교한 결과이다. ``arm-zena-css`` 는 참조 소프트웨어 프로젝트 이름이다.
아래의 기능별 비교는 FVP 전체 동등성이나 실리콘 안전 인증을 뜻하지 않는다.

.. toctree::
   :maxdepth: 1

   zena-gic-fmu
   zena-mhu320
   zena-cmn-s3
   zena-dma350

비교 기준
---------

* 워크스페이스 ``doc/arm_zena_css_dev_guide/`` 의 주소, 인터럽트, System FMU
  레지스터와 ``doc/gic-720ae/`` 의 multiview/TRM 계약.
* ``/srv/arm/arm-auto-solutions/arm-zena-css`` 및 전개된 SCP 2.16,
  TF-A 2.14, TF-M 2.2.2의 RD-Aspen 소비 코드와 FVP 설정.
* FVP 11.31.25를 별도 디렉터리에서 실행했다. 쓰기 가능한 flash/NVM은
  복사하고 원본 image, 기존 실행 인스턴스와 포트를 공유하지 않았다.
  Iris로 실제 reset 값, topology, 오류 주입과 레지스터 전이를 관측했다.
* CMN 구성은 ``rd_asd_cmn_cyprus.yml`` 의 6x4 r2p3 mesh와 실행 중인 FVP
  discovery를 함께 확인했다. 로컬 패키지와 Yocto 실행 파일은 버전 문자열이
  같아도 해시가 다르므로 각각 기록했다.
* MHU/DMA TRM은 ``/build/arm/arm-auto-solutions/doc/`` 및 공식 문서를
  참조했다. 공개 `CMN S3(AE) TRM 107858_0001_03
  <https://documentation-service.arm.com/static/67ca2fbcfdbd9d54ee9450f2>`__ 는
  r0p1이므로 FVP r2p3의 관측값과 동일하다고 가정하지 않았다.
* `MMU-720AE TRM 109745 <https://support.arm.com/documentation/109745/r0p2>`__
  전문은 확보하지 못했다. 제품별 TCU/TBU 식별값이나 안전 레지스터를
  추정하지 않고 기존 SMMUv3 엔진을 실제 requester에 연결했다.

구현 분류
---------

.. list-table:: 현재 구현과 남은 기능
   :header-rows: 1
   :widths: 14 48 38

   * - 항목
     - 구현 및 연결
     - 남은 기능
   * - GIC-720AE / multiview
     - AP 4개 view, SI 3개 view, 960 SPI, RD/SPI 소유권,
       banked enable, SGI/SPI/LPI·ITS 대상 제한과 리셋.
       AP Linux의 기본 view1 계약 유지.
     - 독립적인 view별 DS 전이, 모든 보안/전원 조합,
       AP GIC FMU 주소 및 상위 연결, AXI5-Stream timing.
   * - System FMU
     - FMU0~4, 구성된 전체 record, CR/NC 특성, 주입·임계치·ACK,
       SI GIC leaf → FMU4 → FMU0 → INTID128/129.
       FMU1~4 각각의 상위 CR/NC 전파와 혼합 오류 검사.
     - NI/CMN/MMU/MHU/CPU의 모든 실제 fault producer 연결,
       SSU와 오류 복구 정책, AP leaf별 접근 경로.
   * - MHU-320AE 기능
     - 기존 doorbell, 32/64비트 FCE, 선택적 FIFO,
       push/pop/peek/ACK, tide mark, flush와 상태 저장.
       기존 플랫폼의 기본 채널 계약 유지.
     - TZE, MHU DMA, AE RAS/ECC/FMU와 모든 참조 링크 및
       SCMI 서비스. FVP의 generic MHUv3와 MHU320AE는 구분한다.
   * - CMN-S3AE
     - FVP 106개 노드, 21개 독립 RN SAM, nonhash 범위/target,
       default 경로·정지·주소 오류, 실제 SMMU downstream 연결.
     - HN-S/SLC, hashed routing, CHI/DVM/coherence, RAS,
       QoS/혼잡. 일부 FVP r2p3 register reset/mask 차이.
   * - MMU-720AE 기능
     - PCI requester → SMMUv3 → CMN → RAM, RID/SID와 DT 연결.
       정상 변환·권한 거부·EVTQ·TLBI·bypass/abort·리셋.
       공통 엔진이 설정된 memory link를 우회하던 문제 수정.
     - MMU-720AE 고유 TCU/TBU·RAS/PMU, 전체 FVP SID 폭/기능,
       실제 PCI-to-RN 배선 및 다른 PCI controller.
   * - DMA-350
     - RSE 4채널/32비트, SI 1채널/64비트와 INTID138.
       1D/2D·wrap·fill·link·reload·template, SW trigger,
       peripheral MMIO, global/channel 제어와 보안/IRQ.
     - 외부 trigger/flow-control 전체 배선, stream/GPO,
       실제 bootstrap DMA와 retention, 모든 제품 펌웨어 경로.

SMMU와 CMN의 연결
-----------------

PCI ``pcie.0`` 의 16비트 Requester ID를 Stream ID로 사용한다. ECAM과
MMIO 주소는 개발 가이드의 PCIe 예시를 따르고 MSI/MSI-X는 기존 AP ITS에
연결한다. legacy INTx와 port I/O는 연결하지 않았다. 이는 QEMU generic
PCI host이며 FVP의 controller 구현 레지스터를 재현한 장치가 아니다.

SMMU의 table walk, STE/CD, command/event queue와 최종 변환 접근은 모두
설정된 memory link를 사용한다. 이전 공통 엔진은 이들 접근에 전역 주소
공간을 사용하여 downstream 필터를 우회했다. 회귀 테스트는 CMN RN344를
정지했을 때 실제 PCI DMA가 거부되고 목적지 RAM이 유지되는 것을 검사한다.

RN344 선택과 HN-D 4 default route 초기화는 직접 Linux 부팅용 로컬 계약이다.
FVP의 PCI-to-RN 실제 연결을 확인했다는 의미가 아니다. FVP firmware 실행
전에는 SMMU 접근도 bus error였으며 초기화 후 접근 가능했다. PCI 예시 주소와
AP FMU 범위는 초기화 후에도 현재 Iris 경로에서 bus error를 반환했다.
따라서 해당 접근 결과만으로 장치 부재나 임의 주소의 정확성을 판단하지 않는다.
CPU와 RoS virtio-mmio는 AP 주소 공간을 직접 사용한다.

실행 비교와 해석
----------------

* **CMN discovery:** 실제 FVP와 QEMU의 106개 노드·child pointer·port·unit
  정보가 일치한다. SAM programming의 모든 값이 일치하는 것은 아니다.
  reset trust 비트, cfg2 하위 비트, RCR 접근과 광고된 범위를 넘는 region
  readback 차이는 :doc:`zena-cmn-s3` 에 분리했다.
* **GIC multiview:** 동일 입력의 소유권 변경, 다른 view의 pending clear
  차단, banked control, RD의 LPI 제한과 ITS 접근 결과가 일치한다.
  QEMU의 부팅 기본값은 Linux용 view1 할당이므로 FVP reset 값과 다르다.
* **FMU:** 비교한 control/status/implementation 값과 critical/noncritical
  상위 전파는 일치한다. 160개 관측 field 중 40개 feature 값은 FVP의
  실제 오류 동작과 TRM의 기능 비트 정의가 서로 달라 의도적으로 구분했다.
  세부 근거는 :doc:`zena-gic-fmu` 를 참조한다.
* **DMA:** 동일 ELF를 QEMU TCG와 실제 FVP RSE에서 실행하여 2D reshape,
  wrap, autorepeat, linked fill, SW input/output trigger 5개 항목을 검사했다.
  FVP에서는 원래 bootstrap DMA가 시험 코드를 덮어쓰지 않도록 중지하고
  다른 CPU를 정지한 독립 probe 환경을 사용했다.
* **SMMU:** 동일 illegal command의 GERROR/CMDQ_CONS를 비교한다.
  Non-secure RAM에 queue를 작성한 뒤 오류 command를 CMD_SYNC로 교체하면
  양쪽 모두 consumer index 1, pending error 0으로 복구한다. 복구 후 raw
  ERR 비트는 다르지만 `SMMUv3 IHI0070C 6.3.26
  <https://documentation-service.arm.com/static/608145045e70d934bc69f149>`__ 에서
  오류가 비활성일 때 해당 값은 UNKNOWN이다. 원시 값과 의미상 비교를 모두
  남겼다. qtest 즉시 처리와 FVP scheduler를 같은 타이밍으로 해석하지 않는다.
* **Linux DMA:** PCI virtio 장치의 translated IOMMU group, 실제 데이터 수신,
  ITS MSI-X 완료를 확인한다. 이것은 QEMU guest runtime 증거이며 FVP Linux
  전체 부팅과의 동등성 증거는 아니다.

재현과 증거
-----------

설정된 워크스페이스 빌드 경로는 ``build/qemu`` 이다. 예::

  ninja -C build/qemu qemu-system-aarch64 tests/qtest/zena-smmu-test \
    tests/qtest/zena-css-si-test tests/qtest/arm-dma350-test
  QTEST_QEMU_BINARY="$PWD/build/qemu/qemu-system-aarch64" \
    build/qemu/tests/qtest/zena-smmu-test

동일 MMIO probe는 ``qemu/tests/qtest/zena-fvp-probe.py`` 에서
``--backend iris`` / ``--backend qtest`` 로 선택한다. Iris backend는 호출자가
소유한 격리된 FVP가 정지 상태여야 한다. ``smmu-cmdq`` 는 정지된 SMMU와
RAM queue를 사용하고 FVP scheduler를 잠시 실행하므로 운용 중인 모델에
사용하지 않는다. 변경한 queue buffer와 제어 설정은 복구한다.

실행 입력·명령·해시·관측값·차이와 최종 판정은
``build/zena/fvp-comparison-20261025/verification-summary.json`` 에 둔다.
실패한 초기 시도도 원인 분석 자료로 보존하고, 최종 판정은 지정된 최신
로그를 사용한다. 기존 1차 검증은 ``build/zena/ip-fidelity-20261025/`` 에 있다.

qtest, 실제 guest 실행, FVP 관측, 물리 타이밍/안전 인증은 서로 다른 증거이다.
이 변경은 reference secure boot, 모든 SCMI 서비스, 물리 CHI 일관성 및
실리콘 lockstep·진단 coverage를 검증하지 않는다.
