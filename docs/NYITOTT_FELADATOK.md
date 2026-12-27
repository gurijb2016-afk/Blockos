# BlockOS: nyitott feladatok

Állapot: 2026-12-26. A részletes bizonyítékok a `docs/SPACE_TRACEABILITY.md` fájlban vannak.

## 1. Megbízhatóság és hibatűrés

### 1.1 Hang-felismerés és reset-döntés
A haladásfigyelő (`kernel/progress_watch.*`) jelenleg csak naplóz. Kell egy döntés arról, hogy a 30 másodperces csend után resetel-e a rendszer. Ennek kockázata a boot-hurok, ezért a bekapcsolás előtt a boot-fázisokat külön tesztelni kell. Ismert korlát: a `cli`-val lefagyó kernelt a timer-alapú felügyelet nem látja, ehhez hardveres watchdog kell.

### 1.2 Watchdog bekötése
A `safety::Watchdog` (`safety/safety.hpp`) host-oldalon tesztelt, de a kernelhez nincs kötve. A meglévő `blockos_space_tick` heartbeat-je az ISR-ben frissül, ezért szoftveres lefagyást nem jelez. Javaslat: a munkaciklus-előrehaladást kell a watchdog etetéséhez használni.

### 1.3 Állapotvédelem
A `safety::GuardedRecord` (CRC-32, három példány, többségi javítás) host-oldalon tesztelt, de nincs használatban. A `drivers/device_manager.cpp` saját SECDED ECC-s és két példányos állapota nincs tesztelve. Ki kell választani, melyik védelmet használjuk, és a másikat ki kell vezetni.

## 2. Ütemezés

### 2.1 Az aktív ütemező azonosítása
Két ütemező-fájl van (`kernel/preempt.cpp` és `kernel/scheduler_preempt.cpp`), és a `scheduler-deadline.cpp` is létezik. Meg kell állapítani, melyik fut a felhasználói processzeken.

### 2.2 Prioritások és költségvetés
Jelenleg körforgós ütemezés fut, prioritás és időkeret-költségvetés nélkül. Ezt a 2.1 eredménye alapján kell eldönteni.

### 2.3 Terhelés alatti mérés
A `jitter` mérés csak idle rendszeren készült. Terhelés alatt és hosszú rendszerhívásoknál a késleltetés ismeretlen. A timer 500 Hz-es, így a felbontás 2 ms.

### 2.4 Nem megszakítható rendszerhívások
A rendszerhívások futás közben nem szakíthatók meg. A leghosszabb hívás méréséhez a kernelben időzítést kell tenni.

## 3. Partíciók

Nincs időpartíciós ütemezés (ARINC 653 szemlélet). A processzek memória-izolációja megvan, az időpartíciók nincsenek.

## 4. Buszok és eszközök

- SpaceWire-driver nincs.
- MIL-STD-1553-driver nincs.
- Mindkettőhöz hardver és teszteszköz kell, hardver nélkül nem tesztelhető.

## 5. Tesztelés és folyamat

- Nincs CI. A VM-tesztek kézzel futnak, a futtató szkript nincs a repóban (`/tmp/claude-0/qemu_dolphin.sh`).
- Nincs golden-log összehasonlítás.
- Nincs lefedettség-mérés.
- Nincs követelmény-alapvonal, felülvizsgálati jegyzőkönyv és független ellenőrzés.

## 6. LinuxKPI

- A réteg (`linuxkpi/`) boot-öntesztje lefut, valódi Linux-driver még nincs portolva.
- Hiányzik a `krealloc`. A mutex spinlock, alvás nincs.

## 7. Telemetria

A 1 Hz-es állapotkeret küldése most már task-kontextusban történik, de a hálózati kimenetet nem láttuk, mert nincs földi kapcsolat a VM-ben.

## 8. Magyar billentyűzet és terminál

- A `bterm2` 10x20-as, antialiasing-os font és Latin-2 kiírás kész, a telepítés és a VM-teszt még hiányzik.
- A PS/2 keymap csak US-kiosztású (`drivers/keymap.hpp`). Kell egy magyar (QWERTZ) kiosztás, ISO-8859-2 bájtokra leképezve.

## 9. Egyéb korábbi hibák

- Az mmap/munmap védelmek futtatása kész, de a kernel többi túlcsordulási helyét még nem teszteltük.
- A Qt-s binárisok a dinamikus betöltőben hibáznak (`ld.so`).
- A Firefox nincs a rootfs-ben, GTK-backend és betöltő-javítás kell hozzá.
- A `pread` hiányzik a libc-ből.
- A `poll()` nem vár a timeoutra.

## 10. Takarítás (engedélyt kér)

- `kernel/boot_font8x16.h`: használaton kívüli, az asszisztens hozta létre.
- Régi tesztbinárisok a rootfs `/usr/bin` mappájában (`bosdolph*`, `qtlaunch*`, `fbread`, `lsqt`, `bosx*`, `ptest` és mások).

## Javasolt sorrend

1. Magyar billentyűzetkiosztás és a `bterm2` telepítése (kicsi, látható eredmény).
2. Ütemező azonosítása (2.1), majd a terhelés alatti mérés (2.3).
3. A reset-döntés meghozatala (1.1), a watchdog bekötése (1.2).
4. Állapotvédelem egységesítése (1.3).
5. Partíciók, buszok, folyamat (3, 4, 5).
