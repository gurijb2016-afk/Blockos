# OpenSSF Best Practices (passing szint): hiánylista

Ez önellenőrzés, nem tanúsítvány. A badge-et a projekt maga igényli a bestpractices.dev oldalon, önbevallás alapján, díjmentesen. Az alábbi állapot a fa 2026-12-26-i tartalma alapján készült.

## Már megvan

- **Licenc:** `LICENSE` a gyökérben.
- **Dokumentáció:** `README.md`, `CODE_OF_CONDUCT.md`.
- **Build-rendszer:** `Makefile`, a kernel `make build/BOOTX64.EFI` paranccsal fordul.
- **Automatikus tesztek:** `make test` futtatja a `tests/host/` alatti tesztket. Emellett van `kernel/crypto/tests/crypto_smoke_test.cpp`, `kernel/cmd/cmd_test.cpp`, és a boot-öntesztek (LinuxKPI).

## Hiányzik vagy hiányos

1. **Verziókezelés és nyilvános forrás:** a fa nem git-repó. A badge-hez nyilvános, verziókezelt forráskód-tároló kell. Ezt el kell dönteni (hol legyen, nyilvános-e).
2. **Hibabejelentés és sebezhetőség-jelentés:** nincs `SECURITY.md` és nincs `CONTRIBUTING.md`. Kell egy valódi kapcsolattartási csatorna, amelyre a jelentések érkeznek. Ezt a projekt tulajdonosának kell megadnia, nem találhatom ki.
3. **Tesztelési folyamat:** a host-oldali tesztek most már egy paranccsal futnak: `make test` (`tests/host/`, 56 ellenőrzés). A VM-tesztek továbbra is kézzel futnak, a futtató szkript nincs a repóban; ezt dokumentálni kell.
4. **Folyamatos integráció (CI):** nincs. A GitHub Actions vagy hasonló pipeline kell, amely a build-et és a host-teszteket minden változtatásra lefuttatja.
5. **Statikus elemzés:** nincs futtatva. Kell cppcheck vagy Clang static analyzer, és az eredmény dokumentálva.
6. **Dinamikus elemzés:** nincs. Sanitizer-futtatás (ASan/UBSan) a host-oldali kódon lehetséges, a kerneltől független részeken.
7. **Figyelmeztetési zászlók:** a fordítás -Wall -Wextra szinten futtatható, ez még nincs bekapcsolva következetesen.
8. **Kriptográfia:** a `kernel/crypto/` mappa van, dokumentált kriptográfiai gyakorlat és a használt algoritmusok leírása kell.
9. **Ismert sebezhetőségek:** nincs ellenőrzés a függőségekre, és a kernel bizonyos részeihez kapcsolódó hibák nyitottak (lásd `docs/NYITOTT_FELADATOK.md`). Ezeket dokumentálni kell.

## Döntést igénylő pontok (tőled kell)

- A repó nyilvános lesz-e, és hol (GitHub, GitLab, saját szerver)?
- Melyik e-mail cím vagy csatorna kapja a biztonsági jelentéseket?
- Ki a projekt karbantartója, és van-e második kulcsember (a "bus factor" pont megköveteli a 2-t a magasabb szinteken)?

## Javasolt sorrend

1. Nyilvános repó és verziókezelés, a döntés után.
2. `SECURITY.md` és `CONTRIBUTING.md` a megadott csatornával.
3. `make test` egységes tesztparanccsal és CI-pipeline.
4. Statikus elemzés, figyelmeztetési zászlók, sanitizer-futtatás.
5. Kriptográfiai dokumentáció és a nyitott hibák nyilvános listája.
6. A bestpractices.dev-en a pontok kitöltése, az önbevallás.
