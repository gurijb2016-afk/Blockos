# BlockOS Security Target (tervezet, EAL1 célra)

**Állapot:** tervezet. Nem értékelt, nem tanúsított. Ez a dokumentum a lehetséges értékelési célt és a jelenlegi bizonyítékokat rögzíti, és megnevezi azokat a pontokat, amelyeket az értékelés előtt le kell zárni. A tervezet 2026-12-26-i kódállapotot tükrözi.

---

## 1. ST bevezetés

- **ST címe:** BlockOS biztonsági célkitűzések (tervezet)
- **TOE (értékelés tárgya):** a BlockOS kernel, x86-64 UEFI kiadásban (`build/BOOTX64.EFI`), a hozzá tartozó rendszerhívási réteg és a beépített drivereken keresztül elérhető kernelfunkciók.
- **TOE verzió:** nincs még kijelölve. Az értékeléshez egy rögzített, címkézett kiadás kell (például git-tag és egy reprodukálható build).
- **Értékelési szint (EAL):** EAL1 (célként).
- **Konformitási állítás:** CC Part 2 kiterjesztett komponensek nélkül; a Part 3 követelmények az EAL1 csomag szerint.

## 2. Konformitási állítás

Az ST a Common Criteria 3.1 (vagy aktuális változat) szerinti EAL1 csomagot követi. Nincs PP (Protection Profile) konformitás. Az értékelő laboratórium és a tanúsító hatóság kiválasztása még nyitott döntés.

## 3. TOE leírás

### 3.1 Fizikai és logikai határ
A TOE egy monolitikus x86-64 kernel, amely UEFI-ból indul. Feladatai:
- processzkezelés (128 fix processz-slot, körforgós ütemezés, `kernel/preempt.cpp`),
- virtuális memória és processzenkénti címtér (`pml4` alapú, `arch/86_64x/paging.cpp`),
- rendszerhívási réteg, amely a natív BlockOS-hívásokat és egy Linux-ABI részhalmazt kezeli (`kernel/user_syscall.cpp`),
- fájlrendszer-kezelés (VFS, FAT32, ext4 olvasás),
- hálózati verem (IPv4, IPv6, UDP, e1000 és RTL8139 driver),
- TTY és karakteres eszközök,
- csatlakoztatott hardverek driver-rétege (PCI, AHCI, NVMe, USB xHCI, PS/2, VirtIO),
- titkosítási könyvtár (`kernel/crypto/`), amely még nincs értékelve.

### 3.2 Nem része a TOE-nek
- UEFI firmware és a benne lévő biztonságos rendszerindítási lánc,
- a rootfs-ben lévő felhasználói programok (`/usr/bin/*`), a libc és a dinamikus betöltő (`ld.so`), kivéve, ha az értékelés ezeket külön kéri,
- a hardver és az ott futó mikrokód,
- a Qt és a grafikus rétegek, amelyek jelenleg nem működnek (lásd 7. szakasz).

### 3.3 Használati feltételek
- Egyfelhasználós, többprocesszes környezet, megbízható adminisztrátor.
- A kernel a hardvert megbízhatónak tekinti, kivéve a PCI-eszközöket és a hálózati bemenetet, amelyek nem megbízhatóak.

## 4. Biztonsági problémadefiníció

### 4.1 Feltevések (A)
- A-HW: a hardver megfelel az x86-64 specifikációnak, a memóriavédelmi mechanizmusok (MMU, NX, SMEP ha elérhető) működnek.
- A-ADM: a rendszert megbízható adminisztrátor üzemelteti, aki nem rosszindulatú.
- A-FW: az UEFI firmware nem sérült, a rendszerindító képfájl a telepített verzió.

### 4.2 Fenyegetések (T)
- T-PROC: egy felhasználói processz megpróbálja olvasni vagy írni egy másik processz vagy a kernel memóriáját.
- T-SYSC: rosszul formázott vagy túlcsorduló paraméterek a rendszerhívásokban (például mmap, munmap, read) kernel-memória elérésére vagy összeomlásra.
- T-NET: rosszindulatú hálózati csomag hibát vagy memóriasérülést okoz a veremben.
- T-PHYS: hibás memóriacella vagy sugárzás miatti bitfordulás a kernel állapotában.
- T-DEV: rosszindulatú PCI- vagy USB-eszköz DMA-n keresztül olvas vagy ír memóriát.

### 4.3 Szervezeti biztonsági szabályok (P)
- P-NONE: nincs előírt szervezeti szabály a tervezetben; ezt az értékelés előtt meg kell határozni.

## 5. Biztonsági célkitűzések

### 5.1 A TOE célkitűzései (O)
- O-ISO: a processzek címtere el van választva egymástól és a kerneltől (ring3/ring0 és processzenkénti PML4).
- O-PARAM: a rendszerhívások minden címet és hosszt ellenőriznek, mielőtt használnák őket (például `is_user_range`).
- O-RESID: felszabadított memóriaoldal nem ad ki korábbi processz adatot (ez még nincs bizonyítva, lásd 7. szakasz).
- O-HEALTH: a kernel észleli a haladás hiányát, és naplót ír (jelenleg csak naplóz, nem resetel).
- O-STATE: a kritikus állapot sérülését észleli és javítja (van CRC- és SECDED-alapú mechanizmus, de nincs egységesen bekötve).
- O-AUDIT: a biztonsággal kapcsolatos eseményeket rögzíti. Ez jelenleg nincs megvalósítva.

### 5.2 Környezeti célkitűzések (OE)
- OE-ADM: az adminisztrátor betartja a telepítési és üzemeltetési útmutatót.
- OE-FW: az UEFI firmware és a rendszerindító lánc védelme az üzemeltetőé.

## 6. Biztonsági követelmények

### 6.1 Funkcionális követelmények (SFR, becsült)

| SFR | Leírás | Állapot |
|-----|--------|---------|
| FDP_ACC.1 / FDP_ACF.1 | Memória-hozzáférési szabályok processzek között | Részben: a PML4 elkülönítés megvan, a teljes szabályrendszer nincs dokumentálva |
| FPT_SEP.1 | Kernel és felhasználói tartomány elválasztása | Részben: ring3/ring0 és címtartomány-ellenőrzés megvan |
| FDP_RIP.1 | Maradék információ védelme | Részben igazolt: `paging::alloc_page` nullázza a lapot kiosztáskor, a `tests/vm/residtest.c` VM-futtatásban 0 nem nulla bájtot mért. A `dma::alloc`-ot közvetlenül használó driver-bufferek nincsenek külön ellenőrizve. |
| FAU_GEN.1 | Auditnapló | Részben: `kernel/audit.*` gyűrűpuffer. Naplózva: processz-indítás (execve), mmap- és munmap-elutasítások. VM-ben igazolt. Hiányzik: az auditnapló kiolvasása felhasználói oldalról, az eseménytípusok teljes listája, és az időbélyeg. |
| FCS_* | Kriptográfia | A könyvtár létezik, nincs értékelve |
| FIA_* | Azonosítás | Nincs dokumentált azonosítási modell |
| FRU_RSA.1 | Erőforrás-kiszolgálás | Nincs bizonyítva, lásd haladásfigyelő |

### 6.2 Biztonsági hozzárendelés (EAL1 bizalmi követelmények)
EAL1 szinten a szükséges komponensek a CC szerint: ADV_FSP.1, AGD_OPE.1, AGD_PRE.1, ALC_CMC.1, ALC_CMS.1, ATE_IND.1, AVA_VAN.1.

| Komponens | Mit kell bizonyítani | Állapot |
|-----------|----------------------|---------|
| ADV_FSP.1 | Funkcionális specifikáció a TOE interfészeiről | Nincs írva |
| AGD_OPE.1 | Üzemeltetési útmutató | Nincs írva |
| AGD_PRE.1 | Telepítési útmutató | Nincs írva |
| ALC_CMC.1 | Konfigurációkezelés | Nincs verziókezelt repó |
| ALC_CMS.1 | A TOE azonosítása | Nincs kijelölt verzió |
| ATE_IND.1 | Független tesztelés | Van néhány saját teszt, külső tesztelés nincs |
| AVA_VAN.1 | Sebezhetőség-vizsgálat | Nincs elvégezve |

## 7. TOE összefoglaló specifikáció

A jelenlegi kódállapot alapján a következő biztonsági mechanizmusok létezhetnek, de mindegyik külön ellenőrzést igényel:

- **Memóriaizoláció:** processzenkénti PML4, a címtartomány ellenőrzése a rendszerhívásokban (`is_user_range`, mmap és munmap határellenőrzés). A mmap/munmap tartományvédelmet futtatásban is ellenőriztük (`mmaptest`, 7/7).
- **Állapotvédelem:** CRC-32-alapú, háromszoros példányos állapotvédelem a host-oldali tesztekben igazolt (`GuardedRecord`), a kernelbe még nincs bekötve. A `device_manager.cpp` SECDED ECC-s és két példányos állapota nincs tesztelve.
- **Haladásfigyelés:** a `progress_watch` naplóz 30 másodperc haladás nélkül. Nem resetel. VM-ben igazolt a riasztás.
- **Rendszerindítás:** `g_secure_boot` jelző létezik, a biztonságos rendszerindítás tényleges kényszerítése nincs igazolva.

### 7.1 Ismert hibák, amelyek az értékelés előtt kötelezően lezárandók
- A haladásfigyelő nem igazolt resetel, és nem láthatja a `cli`-val lefagyott kernelt.
- A `blockos_space_tick` heartbeat a timer-tickben frissül, így a szoftveres lefagyást nem jelzi.
- Az ütemező körforgós, prioritás és időkeret nélkül, a kernel rendszerhívásai nem megszakíthatók.
- A Qt-alkalmazások hibáznak a dinamikus betöltőben (`ld.so`).
- A kernel más túlcsordulási helyei nincsenek futtatásban tesztelve.
- A magyar billentyűkiosztás fizikai magyar billentyűzeten nincs ellenőrizve.

## 8. Nyitott döntések

1. A TOE verziójának és a build-reprodukálhatóságnak a rögzítése.
2. A nemzeti tanúsító séma és az értékelő laboratórium kiválasztása.
3. A szervezeti szabályok (P-*) meghatározása.
4. Az AUDIT és az azonosítás hiányának eldöntése: implementálni kell, vagy az ST-ből kihagyható, ha a termék nem kéri.
5. A dokumentációs csomag (ADV, AGD) elkészítése.
6. A kód átvizsgálása licenc-, harmadik fél és titkos adatok szempontjából a beküldés előtt.

## 9. Megfeleltetés (rövid indoklás)

A célkitűzések és a feltevések kapcsolata a 4. és 5. szakaszban látható. A fenyegetések közül a T-PROC és a T-SYSC rendelkezik a legerősebb mögöttes kódbizonyítékkal, a T-PHYS, T-NET és T-DEV kevésbé, a T-DEV-re jelenleg nincs DMA-izolációs bizonyíték.

---

*Ez a dokumentum tervezet. Nem minősül tanúsítványnak, és nem állítja, hogy a termék megfelel bármely Common Criteria követelménynek.*
