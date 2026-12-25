# Roland GP envelope tools

Tests and analysis tools for the GP TV-envelope editor (`src/gui/insEdit/gp.cpp`).
All of them compile the shipped editor math verbatim: `extract_speed.py` cuts the
envelope simulation + speed-calibration block out of the editor source into
`speed.inc`, so the tests can never drift from the real code.

## Files

| file | purpose |
| --- | --- |
| `extract_speed.py` | extracts the sim/speed block from the editor into `speed.inc` |
| `test_speed.cpp` | unit test for the speed controls: Type x Speed decomposition of the exponential branch (family = clock tap, speed = xB..xF,x0..xA), 0..175 linear limit, shape-toggle settle-time matching |
| `env_shape.cpp` | curve-shape analyzer: settle times, t10/t50/t90/t99, `shape90`, hardware grid decode |
| `chart.py` | renders `chart_curves.png` / `chart_grid.png` from the analyzer output (pure python, no matplotlib) |
| `chart_grid.png` | the byte grid: clock x shift, with settle times |
| `chart_curves.png` | normalized curves + the shape90 "type" diagram |

## Build & run

```sh
cd test/gp
python3 extract_speed.py
g++ -O2 -std=c++14 -o test_speed test_speed.cpp && ./test_speed
g++ -O2 -std=c++14 -o env_shape env_shape.cpp && ./env_shape
python3 chart.py
```

## The rate-byte grid (exponential branch 0xB0..0xFF)

The 80 "exponential" rates are a complete **5 x 16 grid**, not a list of
unrelated speeds - and the editor exposes them as two sliders while the file
keeps the raw byte:

* **Type (high nibble) = clock tap = write period**: `B` = every frame,
  `C` = every 4, `D` = every 16, `E` = every 64, `F` = every 128 frames.
  The slider runs F..B (right = finer/faster).
* **Speed (low nibble `n`) = shift field `(10-n) mod 16`** - the exponential
  time constant (error keeps `2^-shift` of itself per write).  The slider runs
  0..15 in the byte order **`xB..xF, x0..xA`** = slowest..fastest (`xA` =
  instant); the shift field wraps around n=11..15, which is why raw byte
  ranges look like a zebra.
* settle time = `f(shift) x writePeriod`; across families at equal speed the
  ratios are exactly **1 : 4 : 16 : 64 : 128** (B : C : D : E : F).

Curve shape (`shape90 = t50/t90`, 0.301 = pure exponential, 0.556 = pure
linear): every rung is a true exponential (~0.30), on slow rungs slightly more
tailed (0.27..0.30) because the envelope dither dominates the last sub-units.
Two visible quirks:

* the fastest rungs `x9/xA` are quantized jumps (15 / 1 writes), not curves;
* slow rungs stall `(1<<(shift-4))-1` sub-units (1/128 level units) short of
  the target - e.g. a release to 0 at rate `0xFB` stops ~16 units above zero.

So the useful grouping is by **shift** (time constant + stall band) within a
**clock** (staircase texture), and equal durations traded across the two axes
are not the same sound: e.g. `0xD0` (3.36 s, 16-frame steps) vs `0xBB`
(3.28 s, 1-frame steps).

The linear branch (0x00..0xAF) is the constant-speed counterpoint: bits 0-3
select a rung of a fixed increment ladder, bits 4-7 the shape/clock taps, and
the ramp snaps onto the target at the end.  Its speed slider is the raw byte
0..175 (already monotonic slow..fast).

## filter range (filter_freq)

`filter_freq.cpp` measures the TVF (state-variable filter) with the exact
chip math (`svf.inc` / `svf_helpers.inc` extracted from
`src/engine/platform/sound/gp/` by `extract_svf.py`):

    cd test/gp
    python3 extract_svf.py
    g++ -O2 -std=c++14 -o filter_freq filter_freq.cpp && ./filter_freq

Results (fs = 24MHz/725 = 33103.45 Hz, impulse ring vs analytic poles):

- The SVF coefficients live in the classic [0,1] Chamberlin range:
  f = coarse/128 + fine/8192 with coarse = level>>1, fine = (level&1)*64,
  which combines to f = ((level+1)>>1)/128 (odd and even levels pair up,
  because the fine term only carries level's bit 0). The natural frequency
  is `fc = fs*asin(f/2)/pi`: level 1 = 41 Hz, 64 = 1.32 kHz, 128 = 2.66 kHz,
  255 = 5.52 kHz. The measured ring frequency matches the formula within
  0.5% across the whole level range 1..255 on both silicon variants
  (saturating "SC-55mkI" and plain "SC-55mkII").
- Damping is the SVF feedback 1/Q with q = damp/128: 0 rings forever
  (self-oscillation at fc), 32 = Q 4 (strong resonance), 64 = Q 2, 127 = Q 1
  (heavily damped, smooth rolloff). Measured Q follows 128/damp, and the
  resonance peak follows the pole angle
  `cos(theta) = (2-g^2-g*q)/(2*sqrt(1-g*q))`, `g = ((level+1)>>1)/128`,
  `q = damp/128`.
- The recursion is stable iff f*(f+q) <= 2 and f*q < 2, i.e. coefficients in
  [0,1] - which the /128 scaling guarantees for every cutoff 0..255 x damping
  0..127 setting. (The earlier /64 scaling put f and q up to 2.0 and diverged
  into full-scale noise at high cutoff with any damping.)

The editor shows `fc` next to the cutoff sliders ("approx X kHz") and labels
the Damping slider with Q = 128/damp.

## key-on initial levels (keyon_init + mkkeyon)

The chip's key-on iteration runs as an INACTIVE voice pass: gpLib zeroes the
TV volume level registers at the end of it and calcTv's inactive cutoff step
rewrites the cutoff level register from the control word alone (the level
term is dropped when `active` is 0), so any initial level written before
key-on is lost - the filter ramp always started from ~0. `keyon_init.cpp`
(extract_tv.py pulls calcTv + the TvShape table verbatim) documents the
quirk and validates the platform's fix: stepEnvelopes re-asserts
`volInit<<7` / `cutInit<<7` right after the key-on iteration (detected via
the AddrControl key latch), before the ramps begin.

    cd test/gp
    python3 extract_svf.py && python3 extract_tv.py
    g++ -O2 -std=c++14 -o keyon_init keyon_init.cpp && ./keyon_init

`mkkeyon.py` builds end-to-end fixtures from demos/amiga/The Amigamen.fur
(system 0x81 -> 0xEA plus a GP envelope feature per instrument):

    python3 mkkeyon.py smoke   # baseline: zcr 366 / rms 4279.7 @ t2.0-2.5s
    python3 mkkeyon.py 255     # cutInit 255 -> open from the first sample
    python3 mkkeyon.py 0       # cutInit 0   -> silent

keyon255 renders loud/bright from t=0 while keyon0 is silent (rms ratio
~120x in the first 300 ms with the fix; without it both come out silent).
Note: the DivInstrumentGP default for cutHighpass is true ("filter wide
open" v0 mix), so fixtures must set the tap explicitly.

The smoke baseline moved from zcr 499 / rms 4201.1 to zcr 366 / rms 4279.7
(see the FCE-DPCM loop-DC section below for why): smoke keeps the Amiga
instruments of The Amigamen.fur untouched and only swaps the system to
Roland GP, so those instruments play through the GP platform with the
*default-constructed* gp fields - and the default cutoff changed from 1 to 0.
All other mkkeyon fixtures set their GP feature explicitly and are bit-for-bit
identical before and after that change (measured, 8 of 9).

## pan macros, full byte (chkpan + mkkeyon pan)

The GP ear-volume registers are a full byte each (RAM2 Pan: [15:8] left,
[7:0] right), so the instrument editor's "Panning (left/right)" macros run
at 0..255 like the engine's channel pan (unity at 128, i.e. the register's
gain byte = value>>1). Legacy Amiga-type instruments keep the 0..127 macro
scale (platform macroPanMul, mirroring macroVolMul/c140's macroPanMul).

`mkkeyon.py pan` builds panLR.fur: instruments of GP type with a macro
feature (panL macro [64], panR macro [255]) at a quiet volume so the
per-ear gains cannot clip. The left ear runs at gain 64/128 = 0.5 and the
right at 255/128 ~ 2.0:

    python3 mkkeyon.py pan
    ./build/furnace -console -nostatus -nocontrols -audio pipe \
      -output panLR.wav -outformat s16 -loops 1 test/gp/panLR.fur
    python3 test/gp/chkpan.py panLR.wav 1.0 3.0   # expect R/L ~ 4

Before the fix the macros were scaled 0..127 -> 0..255 (`(255*v)/127`),
which put both ears at full gain for these values (R/L ~ 2 or ~1); with the
full-byte scale the ratio comes out 3.9-4.0.

## fxsim.py — симулятор DSP-эффектов (реерб/хорус)

Точная Python-копия `effectsSection` + `chorusLfo` из
`src/engine/platform/sound/gp/gp_effects.cpp` (20-битные addclip20/multi,
упаковка ERAM, базы-задержки). Запуск: `python3 fxsim.py` → печатает огибующие
импульсного отклика для 9 углов параметров (time x damp) — все должны
затухать (DECAY-OK) — и проверяет хорус.

Ключевые выводы для прошивки эффектов:
- все внутренние умножения — `c/64` (единица = 64, байты-коэффициенты int8,
  усиление 0..2);
- устойчивость реверба: `hi/64 + mix*(lo_d/64)/(1-f0/64)/(1-hi/64) < ~0.85`,
  поэтому: comb hi = 16..48, mix = 0.5 (env target 64), lo_d = 1, f0 = 0..24;
- раскладка ERAM в `program()`: петли комбов 1628/1600 (49мс), cd 1620/1640,
  тапы 350..1450 слов, хорус-ход 1200±depth вокруг линии r2b[9];
- чтение базы R видит ближайшую базу-запись строго ниже (задержка R-W).

## Подключение DSP (эффекты)

* `writeEffectProgram()` (platform/gp.cpp) пишет программу эффектов после
  `gp.reset()` из настроек чипа: раскладка задержек ERAM + коэффициенты.
  Настройки чипа (sysConf, "Effects (reverb/chorus)"): Reverb time 0..255,
  Reverb damping 0..127, Reverb level 0..255, Chorus rate 0..4095,
  Chorus depth 0..255 (0..38мс), Chorus level 0..255.
* Sends: `DivInstrumentGP.sendA/sendB` (слайдеры в редакторе инструмента,
  0..255, единица = 128) + макросы Ex4 "Send A (reverb)" /
  Ex5 "Send B (chorus)". Фича инструмента GP теперь v4.
* Проверки (все фикстуры — тихие GP-голоса, сравнение с baseline `quiet`):

      python3 mkkeyon.py quiet fx macro phase
      ./build/furnace -console -nostatus -nocontrols -audio pipe \
        -output out.wav -outformat s16 -loops 1 test/gp/<fixture>.fur
      python3 chkfx.py out.wav quiet.wav

  `fx` (сены инструмента), `macro` (одношаговый макрос Ex4 [64] при сенах 0 —
  регрессия «первый шаг макроса ничего не делал») и `phase` (макрос Phase
  Reset [0,1] по кругу — семпл перезапускается) обязаны отличаться от
  `quiet` и не клиппаться. fxsim.py гарантирует затухание реверба для всех
  углов параметров.

## Регрессии макросов (после правок keyOnChip)

* Первый шаг макросов Send A/B: `keyOnChip` писал SENDS=0 ПОСЛЕ применения
  макросов в `tick()` и обнулял первый шаг. Исправлено: `keyOnChip`
  переписывает сены через `writeSends(ch)` (значения инструмента/макроса).
  Без фикса `chkfx.py keyonmacro.wav quiet.wav` даёт diff ~0 (FAIL).
* Макрос Phase Reset подключён (как в c140): значение 1 при активном канале
  обнуляет позицию семпла (AddrCurrent := AddrStart) и пишет Phase=0.
* Макрос Waveform для GP скрыт в редакторе (волновых таблиц у GP нет).

## Регрессия воспроизведения сэмплов (chkbig.py)

    python3 test/gp/chkbig.py     # нужен build/furnace в корне репо

Строит минимальный GP-модуль с одним длинным 16-битным сэмплом (600000
сэмплов — его поток в wave ROM обязательно пересекает границу 0x80000):
синус 440 Гц с тремоло 2 Гц, нота на центральной скорости сэмпла (~108).
Проверяет сразу три бага воспроизведения сэмплов (2026-12-23):

1. **Банковая ошибка wave ROM**: раньше весь 16-МиБ образ ставился как один
   чип-селект 0, и всё выше 0x80000 читалось как нули — голос замирал
   посреди сэмпла. Тест ждёт сигнал до конца сэмпла.
2. **Ошибка декода DPCM**: ядро читало не ту половину ниббла экспоненты и
   сдвигало адрес на байт для каждого второго блока — воспроизведение было
   шумом на любой ноте. Тест ждёт сыгранный тон ~440 Гц и тремоло ~2 Гц
   (у шума — тысячи пересечений нуля, у неверного декода — мусор).
3. **Нестабильность SVF**: при cutoff=255 и damping=127 фильтр самовозбуждался
   в полномасштабный шум. Тест намеренно ставит эти крайние настройки и
   требует чистый тон, не упирающийся в рельсы.

На старом коде тест падает (шум ~7500 Гц вместо 440 Гц), на новом — проходит.

## Пресеты эффектов из настоящего SC-55 (nuked-sc55)

Реальные коэффициенты реверба/хоруса живут в прошивке MCU, но вытаскивать
их реверсом не нужно: `test/gp/nuked-sc55/` — headless-обёртка над
Nuked-SC55 (vendored, GPLv2; наш GP-чип — его же кремний). `sc55mon`
загружает комплект ПЗУ модуля, прогоняет эмуляцию и мониторит регистры
эффектов GP-чипа (Ram2[28..31] = FxA/FxB/Dac/Lfo, Ram1[31] = линия хоруса):
после каждого GS-макроса реверба/хоруса (SysEx 40 01 30 / 40 01 38)
снимается снимок регистров.

Сборка и запуск (SDL не нужен — sdl_shim/):

    sh test/gp/nuked-sc55/build.sh
    ./test/gp/nuked-sc55/sc55mon <romdir> --model mk2 --out dump.csv

Комплекты ПЗУ (имена файлов, кладутся в <romdir>):
- SC-55mk2: rom1.bin, rom2.bin, waverom1.bin, waverom2.bin, rom_sm.bin
- SC-55mk1: sc55_rom1.bin, sc55_rom2.bin, sc55_waverom1.bin, sc55_waverom2.bin, sc55_waverom3.bin
- SC-55ST: rom1.bin, rom2_st.bin, waverom1.bin, waverom2.bin, rom_sm.bin
- CM-300: cm300_*, SCB-55: scb55_*, SC-155: sc155_*, JV-880: jv880_*

Дамп -> таблица пресетов Furnace (8 реверб-макросов x 8 чорус-макросов):

    python3 test/gp/nuked-sc55/sc55presets.py dump.csv \
      > src/engine/platform/sound/gp/gp_fx_presets.inc

После этого в конфиге чипа становятся активны "Reverb type"/"Chorus type".
Имена взяты из GS-таблицы SC-55 (owner's manual, implementation chart):

- reverb 40 01 30: Room 1, Room 2, Room 3, Hall 1, Hall 2, Plate,
  Delay, Panning Delay;
- chorus 40 01 38: Chorus 1, Chorus 2, Chorus 3, Chorus 4,
  Feedback Chorus, Flanger, Short Delay, SD Feedback.

Макроса "Off" у SC-55 нет вообще — эффект приглушается ползунком
Reverb/Chorus Level (или нулевым send), поэтому последняя строка списка —
"Panning Delay"/"SD Feedback", а не "Off". "Custom" — ручные слайдеры ниже.
Пока дампа нет, gp_fx_presets.inc помечен как not captured и движок
считает программу по слайдерам (текущее поведение).

## Реальные пресеты с ПЗУ SC-55 mk1 (2026-12-23)

Дампы `test/gp/nuked-sc55/dumps/sc55mk1_*.csv` сняты с настоящих ПЗУ базового
SC-55 (mk1) пользователя: CPU 1.00/1.10/1.20/2.00, PRG 1.00/1.10/1.20/1.21/2.00
(волновые ПЗУ — логические дампы "ROLAND GSS INTERNAL VER0.20", sc55mon теперь
сам определяет такие и не делает обратный скрембл). Каждый дамп — 65 снимков
регистров: загрузка + 8x8 матрица GS макросов реверб/чорус.

Сравнение версий (против cpu120_prg120):
- prg 1.21 == prg 1.20 (0 отличий);
- cpu 1.00: 118 слов (в основном чорус, r2_31[8..10]);
- cpu 1.10: 33 слова;
- cpu 2.00: 244 слова (иной входной фильтр r2_30[1], задействованы r2_29[10..11]).

В репозитории лежит таблица из cpu 2.00/prg 2.00 (`gp_fx_presets.inc`);
переключить на другую версию = один запуск sc55presets.py по её дампу.

Проверка стабильности каждого пресета — chkpresets.py (прогоняет слова через
зеркало fxsim на 200k отсчётов, все 64 пресета v2.00 проходят):

    python3 test/gp/nuked-sc55/chkpresets.py test/gp/nuked-sc55/dumps/sc55mk1_cpu200_prg200.csv

Ловушка, пойманная при встраивании пресетов: в окне адресов Ram2 физически
существуют только слова 0..11 (0x10..0x1F и 0x30..0x37). "Слова" 12..15
попадают в config-регистры чипа 0x3C/0x3D и select_channel 0x3E — запись
туда переконфигурирует чип (слово 14 обнуляет config_reg_3c/3d и полностью
убивает вывод). Прошивка в дампах держит их нулями, движок пишет только
0..11 (см. writeEffectProgram в gp.cpp).

## Имена пресетов против импульсных откликов (chkirs.py, 2026-12-23)

Изначально подписи пресетов были сдвинуты относительно настоящей
GS-таблицы SC-55 (в списке были выдуманные "Off" и не было Room 3 /
Feedback Chorus): пункт, подписанный "Pan Delay", на деле оказывался
обычным макросом Delay, а настоящий Panning Delay прятался под подписью
"Off". Имена исправлены по мануалу SC-55 и закреплены измерением:
`python3 test/gp/chkirs.py` играет клик с поднятым send в каждый пресет и
проверяет импульсный отклик:

- Delay (макрос 6) — чистые центральные повторы ~108/216/325 мс,
  соотношение L/R как у прямого звука;
- Panning Delay (макрос 7) — повторы ЧЕРЕДУЮТСЯ между каналами
  (L, R, L, R каждые ~108 мс) — это и есть "панорамирующий" дилэй;
- Short Delay (макрос 6) — 2 тапа, Short Delay FB (макрос 7) — 4 тапа
  с обратной связью;
- Custom + Reverb level 0 — только прямой звук, без откликов.

Вывод про архитектуру: на GP нет "программ DSP" — секция эффектов это
фиксированная микропрограмма (см. выше), а каждый именованный пресет —
лишь конфигурация её регистров (ERAM-линии + коэффициенты + слова хоруса),
рецепт которой прошивка SC-55 записывала в чип при выборе GS-макроса;
Furnace воспроизводит эти дословные слова, снятые с настоящих ПЗУ mk1.

## Ручной режим регистров эффектов (chkmanual.py, 2026-12-23)

Вместо шести базовых ползунков (reverb time/damping/level, chorus
rate/depth/level) в конфиге чипа теперь редактируются ВСЕ коэффициенты
секции эффектов — то, что прошивка SC-55 писала в чип сама:

- `fxWordsA` (12 слов) — ERAM-адреса линий реверба A;
- `fxWordsB` (12 слов) — ERAM-адреса линий реверба B + вход хоруса;
- `fxWordsC` (12 слов) — коэффициенты (огибающая, фильтры, гейны
  выходов, allpass/comb, демпфирование, LFSR шумоподавления);
- `fxWordsL` (12 слов) — хорус/LFO (скорость, фильтр, гейны тапов,
  адресное управление, фаза);
- `fxWordsLine` (3 слова) — END/LOOP/CUR линии хоруса (20 бит).

В интерфейсе это hex-сетки с подсказкой о роли каждого слова (роли
выведены из микропрограммы gp_effects.cpp). Сетка ВСЕГДА показывает
слова, которые реально получит чип: при выбранном пресете — слова
пресета, при fxManual — ручные слова, иначе — слова, вычисленные из
старых ползунков (формулы сохранены побитово: старые модули звучат
идентично). Редактирование любого слова переводит чип в Custom + ручной
режим — так настройка больше не игнорируется при выбранном пресете.
Приоритет в движке: ручные слова > пресет > ползунки.

Регрессии (`python3 test/gp/chkmanual.py`):
1) ручные слова == словам пресета Panning Delay → рендер ПОБИТОВО
   идентичен выбору пресета Panning Delay;
2) ручные слова == вычисленным из старых ползунков → рендер ПОБИТОВО
   идентичен модулю без флагов эффектов;
3) обнуление гейнов выхода реверба в ручных словах убирает эхо даже
   при максимальном send (правка «живая»).

Также проверено: все прежние фикстуры (quiet/keyonfx/keyonpreset/smoke)
рендерятся ПОБИТОВО идентично бинарнику до рефакторинга.

## Именованные подполя регистров (2026-12-23)

Редактор регистров показывает не «голые» hex-слова, а именованные
подполя каждого регистра (например, вместо одного поля
`damping A ([15:8] leak pole, [7:0] gain)` — два поля:
`damping A leak pole [15:8]` и `damping A gain [7:0]`). Разметка полей —
`GpFxField` в `src/gui/sysConf.cpp`: имя, номер слова, сдвиг, маска, формат
(hex8/hex16/dec/чекбокс для однобитных). Роли выведены из микропрограммы;
подсказка при наведении показывает слово регистра и диапазон бит
(«register word C7, bits [15:8]») плюс примечание о семантике. Слова A/B —
это адреса ERAM, они остаются одиночными 14-битными полями, но с полными
именами. Разделение — только представление: при правке значение
запаковывается обратно в те же 16-битные слова, формат хранения и звук не
меняются (все регрессии, включая побитовые chkmanual, зелёные).

## Эффекты трекера для GP: сенды 11xx/12xx (2026-12-23)

В колонке эффектов GP-канала теперь работают:

- **11xx: Set reverb send level (00 to FF)** — уровень посыла в реверб
  (Send A, как MIDI CC91 на SC-55);
- **12xx: Set chorus send level (00 to FF)** — уровень посыла в хорус
  (Send B, как MIDI CC93).

Обоснование ID: в Furnace 0x10–0x7F полностью свободны от глобальных
эффектов (глобальные занимают 00–0F, 80–8A, 90–9F, C0–C3, D3/D4/DC,
E0–EE, F0–FF), и у каждого чипа своё пространство имён. Прецеденты
per-channel send в Furnace: QSound `11xx: Set channel echo level (00 to
FF)` (посыл канала в эффект-секцию чипа — ближайший аналог) и SNES
`12xx: Toggle echo on this channel`. Поэтому 11xx/12xx: 11 = сенд в
реверб (как у QSound, тот же диапазон 00..FF), 12 = сенд в хорус
(соседний, как CC91/CC93 на SC-55 и порядок в редакторе инструмента GP:
«Send A (reverb)», затем «Send B (chorus)»). Порядок «сначала реверб»
совпадает и с QSound (10xx feedback, 11xx level), и с SC-55.

Диапазон значений — полный байт 00..FF, как у макросов Ex4/Ex5 и
ползунков инструмента; в регистр чипа пишется value>>1 (0..127), как и
раньше. Эффект можно ставить в строку с нотой.

Семантика (важно): эффекты персистентны — как CC91/CC93 на реальном
SC-55, посыл не сбрасывается новой нотой. Раньше GP в `DIV_CMD_NOTE_ON`
безусловно перезаписывал sendA/sendB значениями инструмента, что затёрло
бы эффект в строке с нотой (эффекты обрабатываются до note-on). Теперь
инструментальные Send A/B применяются при смене инструмента
(`DIV_CMD_INSTRUMENT`) и, для совместимости с модулями, где первая нота
идёт без колонки инструмента, — на первой ноте; после этого сенды
принадлежат паттерну (эффект или макрос), и note-on их не трогает.
Существующие модули звучат побитово идентично (все фикстуры и модуль
пользователя сверены по md5 до/после).

Регрессии (`python3 test/gp/chkeffects.py`) — всё измеряется по
импульсной характеристике клика:
1) без эффекта, sendA=0 → эха нет;
2) `11FF` в строке с нотой (инструмент sendA=0) → 4 повтора Panning
   Delay, чередование L/R на 107.8/215.5/325.3/433.0 мс — эффект
   работает и в строке с нотой;
3) `1100` в строке с нотой (инструмент sendA=255) → эха нет —
   инструмент перекрыт;
4) `1180` vs `11FF` → пики эха 925 vs 1835 (отношение 1.98 ≈ 2) —
   полный байт значения, регистр = value>>1;
5) персистентность: `11FF` только на первой ноте двухнотного модуля даёт
   эхо после второй ноты, побитово совпадая с контролем «11FF на обеих
   нотах» (7561 против 7561), негативный контроль — 0;
6) `12FF` в строке с ноте (инструмент sendB=0) → 4 тапа SD Feedback на
   22.0/59.9/83.8/121.7 мс;
7) `1200` в строке с нотой (инструмент sendB=255) → тапов нет.

Дополнительно: `-view commands` печатает `GP_REVERB_SEND(255, 0)` и
`GP_CHORUS_SEND(128, 0)` — эффект из паттерна доходит до диспатча;
описания видны в Effect List (цвета 10–1F уже SYS_PRIMARY, GUI не
менялся).

Предложение по дальнейшей раскладке (не реализовано, на обсуждение):
10xx оставить свободным (классический слот «set waveform/patch»),
13xx–17xx — под поканальные параметры (например, фильтр), блок
18xx–1Fxx — под глобальные параметры эффект-секции по образцу SNES
(18 enable / 19 delay / 1A,1B уровни / 1C feedback) — у GP это
прямо ложится на reverb/chorus type/level/time/rate/depth.

## Поканальные эффекты фильтра и громкости 13xx–18xx (2026-12-24)

Шесть эффектов трекера на Roland GP (раскладка выбрана пользователем;
у C64 в Furnace 13xx — резонанс, 14xx — режим фильтра, здесь наоборот,
это сознательное решение):

* `13xx` — уровень среза фильтра (00..FF → TVfCutoffLevel = xx<<7,
  та же шкала, что у слайдера Initial в инструменте);
* `14xx` — демпфирование (биты 6:0, сырое 0..7F, 0 = самовозбуждение,
  127 = сильное демпфирование — как слайдер Damping) + тип фильтра
  (бит 7: 0 = ФНЧ, 1 = ФВЧ) → регистр Control;
* `15xx` — скорость рампы фильтра (байт скорости TVfCutoff);
* `16xx` — цель рампы фильтра;
* `17xx` — скорость рампы громкости (Vol1 — огибающая громкости
  инструмента; Vol2 — громкость колонки, она остаётся за колонкой
  громкости);
* `18xx` — цель рампы громкости (Vol1).

Семантика (формулировки пользователя + синтез, помечено где что):

* `16xx`/`18xx`: если огибающая уже идёт — меняет цель текущей рампы
  (продолжая с текущей скоростью), если закончила работу — ставит
  уровень напрямую (ответ пользователя дословно);
* `15xx`/`17xx`: задают скорость и, если рампа не идёт, «взводят» её —
  следующий `16xx`/`18xx` начинает настоящее скольжение вместо скачка
  (синтез из ответов пользователя — вынесено на подтверждение);
* эффект действует до следующей ноты: каждая нота заново применяет
  инструментальный фильтр и огибающие (keyOnChip сбрасывает состояние
  рамп). Эффект в строке с нотой перекрывается key-on — так и задумано.

Особенность чипа (измерена, см. `probe_tv.cpp`/`probe_chip.cpp`): у
экспоненциальных байтов скорости (например 0x80) shaped-ветка рампы при
выходе уровня точно на цель даёт sum2_l = 0x8000, и маска `& 0x7ffe`
обнуляет множитель громкости — голос замолкает при полностью открытом
уровне. Поэтому регистратор никогда не оставляет «отдыхающий» регистр
рампы с экспоненциальной скоростью: по прибытии (и при взведении) он
закрепляется на мгновенной скорости 0xBA (линейная ветка — уровень
просто держится). Арминг (`15xx`/`17xx` без цели) поэтому беззвучен —
проверено. Скорости рамп (измерено на Vol1 0x20→0xFF): 0xD0 ≈ 0.4 с,
0xC0 ≈ 0.1 с, 0x80/0x90 почти мгновенно, 0xBA мгновенно, 0xE0..0xFF
ползут секундами, 0x00 вообще замораживает shaped-ветку (поведение
чипа, не баг).

Регрессии (`python3 test/gp/chkfilter.py`) — 12 сценариев, всё
измеряется по спектральной энергии/RMS/пикам рендереных модулей:
S1 монотонность 13xx, S2 переключение ФНЧ/ФВЧ битом 14xx, S3
самовозбуждение при damping=0 (пик 2665.7 Гц против расчётных 2663 Гц
для уровня 0x80!) против демпфированного 0x7F, S4 16xx из покоя
напрямую, S5 медленная/быстрая рампа фильтра, S6 16xx перенацеливает
идущую инструментальную огибающую, S7/S10 until_note для фильтра и
громкости, S8 18xx напрямую (×8 к контролю — ровно FF/20), S9 рампа
громкости медленно/быстро, S11 беззвучность взведения, S12 свип вверх
и обратно вниз по обоим. Существующие модули звучат побитово
идентично (все 10 эталонных wav сверены по md5 до/после).

## FCE-DPCM: нулевая дельта цикла и отсутствие накопления постоянной (chkloop)

Жалоба пользователя: «у цикла в итоге ненулевая дельта, и происходит
накопление постоянной» (объект тестирования — сэмпл пилы). Чип
декодирует FCE-DPCM как бегущий аккумулятор: каждый сэмпл добавляет
`delta*scale` (насыщение ±524287, выход `accum>>2`), поэтому цикл
проигрывается чисто только если взвешенная сумма дельт цикла равна нулю
ТОЧНО — иначе аккумулятор уходит на каждом проходе, и постоянная
составляющая накапливается.

### Что было сломано (измерено)

1. **Ненулевая сумма цикла.** Замыкание сумм не выполнялось как следует:
   первый проход входит в цикл на `loopStart`, но записанный там шаг —
   это шаг с КОНЦА цикла, что сдвигало весь первый проход на
   `target[loopStart-1] − target[loopEnd-1]` (константное смещение,
   которое никакое замыкание сумм не убирает: пила, loop 16..64 давала
   −11507 постоянно).
2. **Шов вставлялся не туда.** Сэмпл-шов должен стоять в позиции
   `loopStart`, а первая дельта цикла — на позицию позже (там живёт шаг
   шва); движку передавался `loopStart` как индекс шва, а не первой дельты
   цикла, из-за чего идеальные дельты сдвигались на одну позицию и
   появлялось смещение, пропорциональное `loopStart` (измерено на пиле:
   0→−10.2, 8→+1007.7, 16→+2031.4, 32→+4107.6, 48→+6160.2).
3. **Ниблы блоков сталкивались между сэмплами — главная причина
   накопления в реальном модуле.** Экспонента блока лежит в байте ROM
   `(blockAddr>>5)`, младший нибл если бит 4 адреса блока сброшен, иначе
   старший. Два блока сталкиваются тогда и только тогда, когда их адреса
   сравнимы по модулю 32, т.е. когда они НЕ лежат на 16-байтной сетке.
   В модуле пользователя два сэмпла: у Sample 0 было 65 дельт, и Sample 1
   начинался с 0x8041, поэтому блок 0 сэмпла 1 и блок 4 сэмпла 0 ОБА
   писали младший нибл байта ROM 0x402. Чип читал экспоненту 6 вместо 5
   для последнего блока сэмпла 0, этот блок давал вдвое больше положенного
   на каждом проходе (измерено +2048 за цикл), и постоянная накапливалась
   без ограничения. Внутри одного сэмпла та же коллизия была у guard-блока
   one-shot сэмплов (он начинался не на границе блока) и `total` не
   учитывал выравнивание, так что guard мог залезать в данные следующего
   сэмпла.
4. **Дефолтный фильтр убивал постоянную.** У нового GP-инструмента тип
   фильтра — highpass, а у highpass направление среза ИНВЕРТИРОВАНО:
   cutoff 0 Гц пропускает всё, включая постоянную, тогда как прежний дефолт
   1 — это примерно 45 Гц и постоянную убирал. Измерено на зацикленном
   постоянном сэмпле (усиление 0.2495, audioHiPass=0): highpass/cutoff 0 →
   среднее 2996.0, highpass/cutoff 1 → 7.0, lowpass/cutoff 0 → 0.0. Поэтому
   дефолт cutoff теперь 0 (тип highpass оставлен как есть, по просьбе
   пользователя).

### Что сделано

* `fceEncode` (src/engine/sample.cpp): шов-сэмпл вставляется в позицию
  `loopStart`, в движок передаётся `loopStart+1` (индекс первой дельты
  цикла, где живёт шаг шва), `ideal[0]` всегда стартовый шаг key-on
  (аккумулятор стартует с 0), а замыкание сумм выполняется по региону
  `[loopStart, count)` — ровно тому, который чип проигрывает на каждом
  проходе (измерено прямой трассировкой DPCM-цикла чипа по позиции).
* `renderSamples` (src/engine/platform/gp.cpp): каждый поток начинается на
  16-байтной границе блока, guard-блок тоже, а `total` учитывает
  выравнивание. Для адресов, кратных 16, отображение адрес → (байт нибла,
  половина) инъективно (проверено: 0 коллизий на 4096 блоков), поэтому
  выровненные потоки никогда не делят нибл.
* Дефолт `DivInstrumentGP` (src/engine/instrument.h): `cutInit(0)` и первая
  точка цепи среза `(0, 0xBA)` — тип highpass не тронут. Обе величины
  должны совпадать: точка цепи пишется с мгновенной скоростью 0xBA и
  перебила бы `cutInit`, если бы отличалась. Проверено
  `probe_gpdefault.cpp`. Подстановка для ПУСТОЙ цепи при загрузке старых
  файлов осталась `(1, 0xBA)` — чтобы существующие модули звучали бит-в-бит
  идентично (измерено: пустая цепь даёт 7.0, т.е. срез 1).

### Измеренные результаты (`python3 test/gp/chkloop.py`)

| сценарий | было | стало |
|---|---|---|
| A пила 64, цикл 0..64 (случай пользователя) | −980, дрейф | **−2.9**, дрейф 1.45 |
| B пила 64, цикл 16..64 | −11507 постоянно | **+2030.5**, дрейф −1.64 |
| C синус 256, цикл 0..256 (форма Sample 1) | +310 на 0.25с | **−1.3**, дрейф 0.32 |
| D пила без цикла (контроль) | — | 7968.0, стабильно |
| E дефолтный фильтр пропускает DC | — | hp0=2996.0, hp1=7.0, lp0=0.0 |

Важно про B: пила НЕСИММЕТРИЧНА, поэтому у фрагмента [16..64] есть
собственный положительный DC (сырое среднее +7838); правильный рендер
показывает именно его, а не ноль и не уровень A. Проверено на loopStart
0/8/16/32/48 и на 5 формах (пила, синус, треугольник, меандр, шум):
отрендеренный уровень равен собственному DC выбранного фрагмента ×
усиление (измеренные отношения 1.00..1.13) при нулевом дрейфе.

Модуль пользователя `user_dc.fur` (два сэмпла, раньше — линейный рост до
потолка 32766): среднее по целым периодам −31.35, дрейф между половинами
**0.45**, второй заход песни −30.80 (разница 0.55), диапазон
[−7837..7675] без клиппинга.

Режимы цикла проверены отдельно (пила, loop 0..64 и 16..64): forward —
−3..+2050 стабильно, backward — −8136/−6115 стабильно, ping-pong —
+7000/+7650 стабильно, дрейфа нет ни в одном.

Регрессии: все 6 демо-модулей amiga (Ibiza, The Amigamen,
a_wave_powerhouse, bruno_time, m7 vibe, serendipid) — **бит-в-бит
идентичны**; из 9 GP-фикстур 8 бит-в-бит идентичны по влиянию дефолта
фильтра, и только smoke изменился (amiga-инструменты на GP без явной
GP-фичи получают новый дефолт — измерено max|diff| 13277); looped-GP
рендеры изменились по дизайну (это и есть фикс), не-looped — нет.
`chkfilter.py` (12 сценариев), `chkeffects.py`, `chkpan.py` (R/L 3.969),
`chkfx.py` (4 сценария) — все PASS.

## Трекерные эффекты для DSP: 19xx / 1Axx (chkdsp)

Сырой доступ к регистрам эффект-программы DSP прямо из паттерна — как в
чип-менеджере: `19xx` выбирает регистр, `1Axx` пишет в него значение.
Эффекты в трекере несут один байт, а регистры DSP двухбайтные, поэтому
индекс перечисляет **байты**, а не слова (105 слотов):

| индекс | регистр | содержимое |
|---|---|---|
| 00..17 | Ram2[28] (fxa) | слова 0..11, младший байт, затем старший |
| 18..2F | Ram2[29] (fxb) | слова 0..11 |
| 30..47 | Ram2[30] (dac) | слова 0..11 |
| 48..5F | Ram2[31] (lfo) | слова 0..11 |
| 60..62 | Ram1[31] chorus line | END: биты 7:0 / 15:8 / 19:16 |
| 63..65 | Ram1[31] chorus line | LOOP: биты 7:0 / 15:8 / 19:16 |
| 66..68 | Ram1[31] chorus line | CUR: биты 7:0 / 15:8 / 19:16 |
| 69..FF | зарезервировано | запись ничего не делает |

Чётный индекс = биты 7:0 слова, нечётный = биты 15:8 (порядок как на шине
чипа). Пример записи 16-битного слова:

    1935 1A34   ; dac word 2, младший байт = 0x34
    1936 1A12   ; dac word 2, старший байт = 0x12  -> слово 0x1234

Слова 12..15 каждой группы Ram2[28..31] **не выставлены**: в адресном окне
0x3C/0x3D/0x3E лежат регистры конфигурации/выбора чипа, и запись в них
перенастраивает чип (слово 14 обнуляет config_reg_3c/3d и убивает вывод) —
поэтому захваченные пресеты SC-55 держат их в нуле.

Три доступных слова микропрограмма эффектов пересчитывает **каждую итерацию**,
поэтому запись в них не держится дольше одного цикла чипа (измерено, запись
в любой байт даёт рендер бит-в-бит равный базовому): fxb слова 10/11
(адреса тапов хоруса, их пишет chorusLfo()), lfo слова 9/10 (кроссфейды
хоруса) и dac слово 9 (уровень огибающей самого канала эффектов).

Прочее:

* Защёлка выбора регистра **общая на чип** (DSP-секция одна на все 28
  голосов), поэтому канал, на котором написан эффект, не важен —
  проверено: эффект на канале 5 даёт бит-в-бит тот же рендер, что на
  канале 2.
* В строке эффекты обрабатываются **после** ноты, но key-on не трогает
  эффект-программу (keyOnChip пишет только регистры своего голоса), поэтому
  запись в строке с нотой действует и слышна в хвосте реверба.
* Эффект **runtime-only**: в конфиг модуля он не пишется. При старте
  проигрывания действует конфиг модуля, а на **лупе** песни платформа
  возвращает ровно те байты, которые паттерн трогал (onSongLoop()). Это
  важно, потому что DivEngine::reset() на лупе НЕ вызывается — без этого
  проходы звучали бы по-разному. Существующие 11xx/12xx так себя не ведут:
  измерено, что посыл, выставленный в первом проходе, **переживает луп**
  (в проходе 1 хвоста нет, в проходе 2 он есть) — это поведение движка,
  оставлено как есть.

Регрессии: `python3 test/gp/chkdsp.py` — 9 сценариев, всё измеряется по
импульсной характеристике клика (реверб Panning Delay + хорус SD Feedback,
как в chkirs/chkeffects):

* запись байта, который уже лежит в регистре, даёт **бит-в-бит** базовый
  рендер — так проверена вся карта индексов: индекс 0x35 (старший байт dac
  word 2) со значением 0x40 и индекс 0x34 (младший) со значением 0x00
  (пресет Panning Delay держит там ровно эти байты); для регистров линии
  хоруса — 0x64/0x67 со значением 0x3A, 0x61 с 0x3F, 0x63 с 0xFB, 0x66 с
  0xFC (пресет reverb 8 x chorus 8: END=0x03FFB, LOOP=0x03AFB, CUR=0x03AFC);
* уровень хвоста реверба растёт **линейно** по записанному байту (dac word 2
  старший байт = гейт возврата реверба в левый выход,
  `mix[0] = multi(in, coef>>8)>>5`): подгонка 0.2784·byte + 91.672,
  максимальное относительное отклонение 0.029; то есть предсказание
  микропрограммы подтверждается количественно;
* младший байт того же слова даёт другой эффект (возврат в шину посылов):
  0x00 -> 107.31, 0x40 -> 125.83, 0x80 -> 169.74, а 0x34/0x35 при одном и том
  же значении дают разный результат — порядок байтов подтверждён;
* запись в пересчитываемые регистры (dac word 9, индексы 0x42/0x43) и в
  зарезервированные (0x69, 0x80, 0xC0, 0xFF) — бит-в-бит как без эффекта;
* режим Custom (ползунки, без fxReverbType/fxChorusType) тоже работает:
  базовый хвост 244.236, после `1935 1A00` -> 217.400;
* регистры линии хоруса (60..68) требуют работающего хоруса, поэтому этот
  сценарий использует sendA=0, sendB=255; при sendB=0 запись в них не
  слышна вообще (измерено: никакой разницы);
* стабильность по проходам: клик в строке 0, `1A00` в строке 20 первого
  прохода, три прохода подряд дают хвосты 107.308 / 107.301 / 107.303 —
  как в базовом рендере без эффекта (107.308). Модуль без 19xx/1Axx
  стабилен так же.

Существующие модули не изменились: все 15 фикстур и демо-модулей amiga
(Ibiza, The Amigamen, a_wave_powerhouse, bruno_time, m7 vibe, serendipid)
отрендерены старым и новым бинарём — **15 из 15 бит-в-бит идентичны**, и
это включая границу лупа (`-loops 1` рендерит два прохода). То есть
рефакторинг writeEffectProgram() в computeEffectProgram(), вызов
onSongLoop() и новые команды диспатча ничего не меняют, пока 19xx/1Axx не
используются. `chkloop.py`, `chkfilter.py`, `chkeffects.py`, `chkirs.py`,
`chkpan.py` (R/L 3.969), `chkfx.py` (4 сценария), `probe_gpdefault` — все PASS.


## GP-фильтр TVF: установка в обход рампы и реальная разрешающая способность

Вопрос: можно ли выставить фильтр GP напрямую, минуя рампу огибающей, и
правда ли, что у него всего 256 срезов и 128 резонансов?

Ответ получен двумя независимыми способами — по арифметике регистра
(строка в строку как в `src/engine/platform/sound/gp/gp.cpp`) и измерением
на слух/по спектру через дословно тот же код фильтра (`svf.inc` из
`extract_svf.py`) и через настоящий чип `gpLib::GP` с реальным
`renderFrame()`. Инструменты: **`probe_svfres.cpp`** и **`probe_svfhold.cpp`**.

### 1. Можно ли выставить фильтр без рампы — да, двумя способами

Сам звуковой тракт рампы не содержит: SVF читает `ram2[ch][TvCutoffLevel]
напрямую, каждый сэмпл. Но этим регистром **владеет механизм огибающей** —
`calcTv()` перезаписывает его из слова управления (`target<<8 | rate`) на
каждой итерации чипа, когда разрешает его тактовый генератор огибающей.
Поэтому «выставить в обход рампы» возможно двумя способами, и оба измерены
на настоящем чипе (голос играет широкополосный шум из ROM, демпфирование 0,
частота пика спектра на выходе = частота среза):

| способ | что происходит | измерено |
|---|---|---|
| **rate 0x00 = hold** | `calcTv()` записывает регистр уровня обратно без изменений — прямая запись в `TvCutoffLevel` держится вечно | см. таблицу ниже |
| **rate 0xBA = instant** | `calcTv()` сам за один шаг ставит регистр в `target<<7` и держит его — мгновенная установка без развёртки | target 64/128/192/255 -> регистр 8192/16384/24576/32640, пик 1325.4 / 2667.0 / 4057.1 / 5511.9 Hz |
| рампа работает (напр. 0xF5) | прямая запись затирается огибающей за считанные итерации | после 2048 кадров регистр уехал с любой точки в свою траекторию |

Прямая запись в регистр (rate 0x00, target 255) — регистрация и звук:

```
poke 0x0080 -> регистр   128 (держится)  пик    40.4 Hz
poke 0x0400 -> регистр  1024 (держится)  пик   161.6 Hz
poke 0x1000 -> регистр  4096 (держится)  пик   662.7 Hz
poke 0x2000 -> регистр  8192 (держится)  пик  1317.3 Hz
poke 0x4000 -> регистр 16384 (держится)  пик  2658.9 Hz
poke 0x7F00 -> регистр 32512 (держится)  пик  5471.4 Hz
```

Совпадение с формулой `fc = fs·asin(f/2)/pi`, где `f = coarse/128 + fine/8192`,
точнее 0.3%: 0x4000 -> 2658.9 Hz измерено против 2658 Hz по формуле.

**Важное ограничение (измерено, часть 1b):** hold держит значение только до
`target<<7` — выше «образная» ветка огибающей тянет регистр вниз к цели.
Поэтому слово управления должно иметь старший байт цели не ниже нужного
уровня. При `target 255` потолок = 32640, а это покрывает **весь**
положительный диапазон коэффициента. Измерено:

```
target 200, poke 0x4000 -> 16384/16384  HELD
target 255, poke 0x4000 -> 16384/16384  HELD
target 200, poke 0x7F00 -> 32384/32256  уехало к target<<7
target 255, poke 0x7F00 -> 32512/32512  HELD
target 255, poke 0x7FFF -> 32640/32640  обрезано ровно в target<<7
```

Именно так устроен эффект `13xx` в трекере: он пишет **оба** регистра —
`TvCutoffLevel = level<<7` и `TvCutoff = (level<<8)|0xBA`, то есть ставит
мгновенную огибающую, а не «обходит» её. Обход с произвольным 16-битным
значением (включая младшие биты) даёт только режим hold.

### 2. Срезы: не 256, а 129 — но регистр чипа умеет 8256

Регистр `TvCutoffLevel` — **16-битный**, и чип берёт из него две части:

```c
const int8_t coarse = (int8_t)(filter >> 8);        // биты 15:8, со знаком
const int8_t fine   = (int8_t)((filter >> 1) & 127); // биты 7:1, 7 бит
// коэффициент:  f = coarse/128 + fine/8192
```

То есть один шаг `coarse` = 64/8192 = 0.007812, один шаг `fine` = 1/8192 =
0.000122 — **128 мелких шагов внутри одного грубого**. Но движок (и трекер)
пишут `filter = level<<7` с 8-битным `level`, а при такой записи младшие 7
бит регистра всегда нулевые:

* `coarse = level>>1`, `fine = (level&1)<<6`, откуда `f = ((level+1)>>1)/128`;
* **256 значений level дают 129 различных коэффициентов**: пары (1,2), (3,4),
  …, (253,254) — один и тот же фильтр (127 пар из 127 совпали), а level 0
  (f=0) и level 255 (f=1) — единственные. Измерено по частоте кольца через
  дословный код SVF: один коэффициент — худший разброс 0.126 Hz между
  измерениями, соседние коэффициенты — минимальный зазор **41.025 Hz**;
* через весь 16-битный регистр достижимо **8256 различных положительных
  коэффициентов** (coarse 0..127 × fine 0..127); ещё 8256 дают
  отрицательный `coarse` (регистр >= 0x8000) — они не взрываются, но это
  зеркальный режим, а не нормальный срез.

Тонкие биты реально слышны — измерено на чипе (один и тот же coarse 0x40,
меняется только fine, режим hold):

```
fine   0 -> 2658.9 Hz      fine  64 -> 2707.4 Hz
fine  16 -> 2675.1 Hz      fine  80 -> 2715.5 Hz
fine  32 -> 2683.2 Hz      fine  96 -> 2723.6 Hz
fine  48 -> 2691.3 Hz      fine 112 -> 2739.8 Hz
```

Вывод: «256 срезов» — это потолок для *текущего* пути записи (level<<7), а не
потолок чипа. Через него реально доступно **129** срезов, и шаг между ними
внизу диапазона — 41 Hz. Чип при этом умеет **8256** различных срезов, и все
они достижимы прямым письмом в регистр в режиме hold (пункт 1).

### 3. Резонансы: да, ровно 128

Демпфирование лежит в `Ram2[ch][Control]`, биты 14:8, то есть 7 бит:

```c
const int32_t reg2_6 = (ram2[Control] >> 8) & 127;   // 0..127 -> 128 значений
// q = reg2_6/128
```

* из регистра достижимо ровно **128** различных значений демпфирования
  (перебраны все 65536 слов управления);
* `q = damping/128` — все 128 значений различны математически;
* измерено через дословный код SVF: 122 из 128 дают различимую частоту
  кольца (сетка 0.01 Hz) при одном фиксированном срезе, остальные различаются
  уже ниже разрешения измерения (разница растёт по мере роста демпфирования);
* измерено на настоящем чипе (резонанс = амплитуда спектра ровно на частоте
  полюса фильтра относительно медианы, один и тот же широкополосный источник):
  **113 из 128** шагов демпфирования измеримо различимы, и величина резонанса
  падает с ростом демпфирования:

```
damp   0 (q=0.0000)  полюс 2662.5 Hz  резонанс на полюсе 661.8075
damp  16 (q=0.1250)  полюс 2701.2 Hz  резонанс на полюсе  39.0919
damp  32 (q=0.2500)  полюс 2731.4 Hz  резонанс на полюсе  15.0579
damp  48 (q=0.3750)  полюс 2751.3 Hz  резонанс на полюсе  12.9088
damp  64 (q=0.5000)  полюс 2758.6 Hz  резонанс на полюсе   9.0186
damp  96 (q=0.7500)  полюс 2720.4 Hz  резонанс на полюсе   8.4444
damp 127 (q=0.9922)  полюс 2571.9 Hz  резонанс на полюсе   6.5336
```

`damp 0` (q=0) — это автоколебание, `damp 127` — почти полное затухание.

### 4. Что из этого доступно из паттерна сегодня

* `13xx` — уровень среза: пишет `level<<7` + мгновенную огибающую 0xBA, то
  есть даёт **129** различных срезов (пары соседних значений совпадают);
* `14xx` — демпфирование (сырые биты 6:0, ровно **128** значений) + тип
  фильтра в бите 7;
* тонкие биты регистра среза из паттерна **недоступны**: `19xx`/`1Axx`
  покрывают только секцию DSP-эффектов (каналы 28..31), а `TvCutoffLevel`
  (слово 11) и `Control` (слово 6) — это регистры конкретного голоса, и в
  индексном пространстве `19xx` их нет.

То есть чип умеет 8256 срезов и 128 резонансов, трекер сегодня даёт 129
срезов и 128 резонансов, а прямой путь к остальным 8127 срезам — запись
16-битного регистра в режиме hold, что сейчас возможно только снаружи
через хост-шину (или если расширить `19xx`/`1Axx` на регистры голоса).

## Макросы инструмента GP: Cutoff, Resonance, Volume Ramp Speed/Target (2026-12-24)

Четыре новых макроса в списке GP-инструмента, которыми фильтр и громкость
управляются **из последовательности макросов**, а не из огибающей.
Проверяется тестом `chkmacros.py` (9 измеренных сценариев S1–S9) и пробой
`probe_gpsave.cpp` (сохранение/загрузка флагов).

### Как решено «если огибающая не используется»

Пустая цепочка точек в GP-инструменте невозможна: при загрузке
`readFeatureGP` подставляет vol=(127,0xba), rel=(0,0x40), cut=(1,0xba), и
GUI тоже не даёт удалить последнюю точку. Поэтому «огибающая не
используется» — это **явная галочка `Use envelope`** в инструменте, по
одной на огибающую (Volume и Filter):

* галочка **снята** ⇒ огибающая выключена, параметром управляет макрос;
* галочка **включена** ⇒ работает огибающая, макрос этого параметра
  **игнорируется**.

Обе галочки по умолчанию **включены**, то есть все существующие модули
звучат ровно как раньше. Флаги хранятся в инструменте (версия GP-фичи
стала 5) и переживают сохранение/загрузку.

### Что делает каждый макрос

| Макрос | Слот | Диапазон | Действует при |
| --- | --- | --- | --- |
| Cutoff | `alg` (8) | 0..255 | галочка Filter снята |
| Resonance | `ex2` (6) | 0..127 | галочка Filter снята |
| Volume Ramp Speed | `ex6` (17) | 0..255 | галочка Volume снята |
| Volume Ramp Target | `ex7` (18) | 0..255 | галочка Volume снята |

Resonance — это **сырое демпфирование 0..127, как в `14xx`** (0 —
самовозбуждение, 127 — сильное демпфирование; больше = меньше резонанса),
а не «настоящий резонанс» наоборот. Порядок применения в тике важен:
сначала Volume Ramp Speed (он взводит рампу из состояния покоя), потом
Volume Ramp Target — иначе цель перескакивает мгновенно и скорость не
слышна. Если макроса скорости нет, Target ставит уровень сразу, как `18xx`
в покое.

### Измеренные результаты (`python3 chkmacros.py` → PASS, EXIT=0)

Источник «клик»: после щелчка вход молчит, поэтому фильтр с демпфированием
0 звенит на своей собственной частоте среза, и частота считается по
пересечениям нуля с параболической интерполяцией (тот же метод, что в
`filter_freq.cpp`). Так измеряется срез точно, в отличие от argmax по
спектру на шумовом источнике.

| Сценарий | Ожидалось | Измерено |
| --- | --- | --- |
| S1 Cutoff 64/128/192, огибающая выкл | 1320.6 / 2662.5 / 4050.4 Гц | **1320.6 / 2662.5 / 4050.5 Гц** |
| S2 тот же макрос, огибающая вкл (держит 255) | 5517.2 Гц всё время | **5517.2 / 5517.2 / 5517.2 Гц** |
| S3 огибающая выкл, макроса нет, cutInit 128 | 2662.5 Гц всё время | **2662.5 / 2662.5 / 2662.5 Гц** |
| S4 Resonance 0/64/127, огибающая выкл | звон при 0, тишина при ≥32 | RMS **1821.67 / 0.00 / 0.00**, звон **2662.5 Гц** |
| S5 тот же макрос, огибающая вкл (damp 0) | звон всё время | **1821.67 / 1819.01 / 1820.41** |
| S6 Volume Ramp Target 255/64/16, огибающая выкл | падение ~4× на шаг | RMS **2123.82 / 533.65 / 133.29** |
| S8 тот же макрос, огибающая вкл (держит 200) | как без макроса | **1665.70/1668.13/1668.58 = без макроса** |
| S9 модуль до v5 (флагов нет) + Cutoff | 5517.2 Гц всё время | **5517.2 / 5517.2 / 5517.2 Гц** |

S3 отдельно доказывает, что путь «огибающая выключена» **эквивалентен**
старому пути «огибающая из одной точки»: cutInit=128 с выключенной
огибающей даёт тот же спектр и тот же RMS (пик 2658 Гц, rms 10533.1 в
окне 0.05–0.45 с), что и цепочка ((128,0xba),) со включённой.

### Скорость рампы громкости (S7, измерено)

`volInit=0`, цель 255, скорость задаётся макросом Volume Ramp Speed; RMS по
отрезкам 0.2 с:

```
0xBA (мгновенно)  2119.5 2124.1 2124.8 2123.9 ...   уровень сразу на месте
0xD0               426.8  966.3 1348.4 1604.8 1776.2 1890.4 1966.5 2017.4
0xE0               119.5  302.8  476.3  633.8  776.5  905.3 1021.9 1127.5
0xF0                61.1  157.6  253.8  345.5  432.8  515.8  594.6  669.5
0xFF (самая долгая)  30.8   80.3  130.6  179.9  228.1  275.3  321.2  365.9
0x00 (hold)          0.0    0.0    0.0    0.0    0.0    0.0    0.0    0.0
```

То есть байт скорости действительно управляет длительностью рампы, а
`0x00` замораживает её полностью — тот же hold-режим чипа, что измерен в
`probe_svfhold.cpp`. Без макроса скорости цель ставится мгновенно и
совпадает с `0xBA` до сотых.

### Найденная и исправленная ошибка

Первая редакция ставила `volHold` (уровень, который движок переутверждает,
пока итерация key-on чипа затирает регистры уровней) в **цель** рампы, а
не в уровень, с которого рампа стартует. В результате каждая рампа
громкости от макроса на первом же кадре прыгала в максимум, и макрос
Volume Ramp Speed не был слышен вообще (замер: медленный и мгновенный
варианты давали одинаковые 2124.05). Исправлено: `volHold` обновляется
только в тех ветках, где уровень действительно записывается, то есть
держит стартовую точку рампы.

### Сохранение и загрузка (`probe_gpsave`)

Проба `probe_gpsave.cpp` гоняет **дословно извлечённые** из
`src/engine/instrument.cpp` тела `writeFeatureGP()` и `readFeatureGP()`
(извлекает `extract_gpsave.py`) через настоящие `SafeWriter`/`SafeReader`:

```
47 50 19 00 05 00 FF FF 01 7F BA 00 FF FF 01 00 40 00 FF FF 01 00 BA 4D 01 00 00 00 01
^^GP ^^len=25 ^^v5                                                     ^^ ^^флаги
```

* новый инструмент: оба флага по умолчанию **true**;
* писатель выдаёт версию **5**, последние два байта — `volEnvEnable`,
  `cutEnvEnable`; `cutDamp`/`cutHighpass`/`sendA`/`sendB` остались на
  прежних местах;
* все четыре комбинации флагов переживают запись→чтение, вместе с
  остальными полями и цепочками;
* инструмент **до v5** (без байтов флагов) читается с **обеими
  огибающими включёнными** — то есть старые модули не меняются; то же для
  v3 (без damp/типа/сендов).

### Регрессия

Все прежние тесты проходят: `chkloop`, `chkfilter`, `chkeffects`, `chkdsp`,
`chkirs`, `chkpan` (R/L=3.969), пробы `gpdefault`/`svfres`/`svfset`/
`svfhold`. Отдельно сделан A/B: 15 модулей (6 демо amiga + 9 фикстур
`test/gp`) отрендерены старым бинарём (правки спрятаны в stash) и новым —
**15 из 15 бит-в-бит совпадают**, включая границу цикла. Правка чипа
`src/engine/platform/sound/gp/gp.cpp` не трогалась.

---

## Задача 12.1 — FCE-DPCM: лишний сэмпл в начале цикла

**Жалоба пользователя:** «он в начале цикла добавляет лишний сэмпл, хотя не
должен». Проба `probe_fcesample.cpp` (гоняет настоящий `DivSample::convert()`,
то есть ровно то, что показывает редактор сэмплов) подтверждает жалобу и
показывает **две** ошибки сразу.

### Что было (код 14a9868), измерено на настоящем DivSample

| случай | длина сэмпла | форма волны в точке начала цикла |
| --- | --- | --- |
| saw 64, цикл 16..64 | 64 → **65** | на входе −16320, нарисовано **31744** (ошибка 48064) |
| saw 64, цикл 0..64 | 64 → **65** | на входе −32768, нарисовано **31744** (ошибка 64512) |
| saw 64, цикл 16..48 | 64 → **49** | на входе −16320, нарисовано 15360 (ошибка 31680) |
| sine 256(4), цикл 0..256 | 256 → **257** | на входе 0, нарисовано −2944 (ошибка 2944) |
| sine 256(4), цикл 64..192 | 256 → **193** | на входе 0, нарисовано −2944 (ошибка 2944) |
| sine 256(2), цикл 16..144 | 256 → **145** | ошибка 1069 в начале цикла |

Видны **три** отдельные ошибки энкодера:

1. **Лишний сэмпл в начале цикла.** В поток всегда вставлялся «seam»-сэмпл со
   значением последнего сэмпла цикла. У цикла с `loopStart == 0` он ложился
   ровно в позицию 0 — то есть в самое начало — и рисовался как пик полной
   амплитуды, а сэмпл становился на один длиннее.
2. **Обрезка сэмпла.** `convert()` ставил `setSampleCount(deltaCount)`, а
   `deltaCount` был равен `loopEnd`, поэтому сэмпл с циклом 16..48 из
   64 сэмплов **терял 15 сэмплов** (64 → 49).
3. **Добивка до кратного 16.** Нецикленный сэмпл из 50 сэмплов становился
   64 сэмплами.

### Почему seam вообще существует

Чип GP **не сбрасывает** DPCM-аккумулятор, когда указатель воспроизведения
перескакивает с `AddrEnd` на `AddrLoop` (`DpcmAccum` обнуляется только пока
голос неактивен — `renderVoice` в замороженном `platform/sound/gp/gp.cpp`).
Значит каждый проход цикла декодируется одинаково **тогда и только тогда, когда
дельты цикла в сумме дают ровно 0**. Замерено прямо на чипе: при `spo = 2`
(высокий питч) на каждом перескоке аккумулятор получал **+63** лишних единиц, и
постоянная составляющая ползла вниз на −380 за 150 мс.

Сумма дельт цикла равна `PCM[loopEnd-1] − PCM[loopStart-1]` (при
`loopStart = 0` — просто `PCM[loopEnd-1]`, потому что аккумулятор на key-on
равен 0). Для пилы и для синуса с целым числом периодов она **не нулевая**, так
что поправка неизбежна — весь вопрос в том, куда её положить.

Проверено и отброшено измерением:

* изгибать дельту **до** начала цикла — сдвигает весь цикл на константу и
  сумму цикла не меняет (дрейф 165065 на saw 16..64);
* изгибать дельту, которая **не играется** — она вообще не влияет на
  аккумулятор, значит ничего не замыкает (проверено: режим «lead» не работает
  в принципе);
* не замыкать цикл вовсе — постоянная составляющая накапливается (naive:
  дрейф 214192).

### Что сделано

Энкодер теперь выбирает раскладку по величине поправки `corr`:

* **`corr == 0`** (цикл смыкается сам — обычный случай для цикла, охватывающего
  целое число периодов) — **не вставляется ничего**: поток это ровно одна
  дельта на сэмпл, сэмпл сохраняет длину, волна в редакторе точна, звук точен.
* **`corr` ненулевая и мала** (меньше ~1,6 % от пика сэмпла) — поправка
  изгибает **последнюю дельту цикла**, то есть ровно один сэмпл, и ничего не
  вставляется.
* **`corr` велика** — вставляется seam-сэмпл в `loopStart`, чтобы сам цикл
  остался точным и поправка пришлась на **первый проход, вне цикла**. Длина
  сэмпла при этом **не растёт**, а редактор seam-позицию **пропускает**, так
  что нарисованная волна — ровно сэмпл пользователя.

Отдельно исправлены ошибки 2 и 3: `convert()` для FCE-DPCM больше **не меняет**
число сэмплов. Дополнительно поток может нести до четырёх **хвостовых** дельт,
которые никогда не играются (они нужны, чтобы поиск экспонентного ниббла за
последней позицией цикла попадал внутрь нашего потока) — на длину сэмпла и на
нарисованную волну они не влияют.

### Стало (тот же замер)

| случай | длина сэмпла | форма волны в точке начала цикла |
| --- | --- | --- |
| saw 64, цикл 16..64 | 64 → **64** | ошибка **64** (−16320 → −16384) |
| saw 64, цикл 0..64 | 64 → **64** | ошибка **0** (−32768 → −32768) |
| saw 64, цикл 16..48 | 64 → **64** | ошибка **64** |
| sine 256(4), цикл 0..256 | 256 → **256** | ошибка **0** |
| sine 256(4), цикл 64..192 | 256 → **256** | ошибка **0** (ничего не вставлено) |
| sine 256(2), цикл 16..144 | 256 → **256** | ошибка **3** |
| DC 12000, цикл 16..64 | 64 → **64** | ошибка 32 |

Наибольшая ошибка волны по всему сэмплу упала с **64512 до 0…256** при амплитуде
32768 (0…0,8 %). Точки цикла не сдвигаются ни в одном случае.

### Замыкание цикла не пострадало

Суммы дельт цикла измерены напрямую в потоке — **plain = 0 и chipfolded = 0 во
всех девяти проверенных конфигурациях**, включая saw и DC. Полный прогон через
движок: `chkloop` **PASS**, и по постоянной составляющей результат стал лучше
прежнего:

| сценарий | было | стало |
| --- | --- | --- |
| A, saw 64 цикл 0..64, DC | −196,3 (ожид. −100,4) | **−2,9** |
| C, sine 256 цикл 0..256, DC | −5,3 | **−1,3** |
| F, два сэмпла, DC | −208,9 | **−9,3** |
| E, DC 12000 looped, highpass cutoff 0 | 2921,4 (ожид. 2996,0) | **2996,0** |

### Регрессия

`chkloop`, `chkfilter`, `chkeffects`, `chkdsp`, `chkirs`, `chkmacros` — все
**PASS**; пробы `probe_fcesample` и `probe_fceloop` — **EXIT 0**. Замороженный
чип `src/engine/platform/sound/gp/gp.cpp` не тронут (`git diff` пуст).

---

## Задача 12.3 — щелчки огибающей релиза

**Жалоба пользователя:** «я заметил, что иногда огибающая релиза может
издавать щелчки, но точные причины появления я пока не нашёл». «Иногда»
подтвердилось измерением: при переборе **всех 256** возможных байтов скорости
релиза щелчок давали **150 из 256**.

### Как искали

`test/gp/chkrelease.py` рендерит ноту, потом `OFF`, и меряет максимум
производной `|dx|` на синусе 220 Гц амплитудой 15000. У такого синуса
законченный максимум `|dx|` в установившемся режиме равен **93**; щелчки
доходили до **2410** — то есть в 26 раз больше, чем может дать сам сигнал.

Чтобы отличить **глитч** от **честного жёсткого среза громкости**, критерий
такой: *скачок больше собственной пиковой амплитуды сигнала — это глитч;
честный срез амплитуды превысить не может.*

### Причина (измерено до сэмпла)

В замороженном чипе `src/engine/platform/sound/gp/gp.cpp`, `GP::calcTv()`,
**экспоненциальная ветка** ведёт себя так:

```cpp
if(write && m_regs.nfs) {
  if(xnor) *levelcur = sum2_l & 0x7fff;
  else     *levelcur = target << 7;   // УРОВЕНЬ прижимается к цели
}
if(e == 0) *volmul = sum2_l & 0x7ffe; // а МНОЖИТЕЛЬ берётся из НЕприжатого sum2_l
```

В той итерации, где уровень перешагивает цель, регистр уровня прижимается к
`target<<7`, а множитель громкости вычисляется из **неприжатой**
экстраполированной величины `sum2_l`. Если она ушла в минус, `sum2_l & 0x7ffe`
превращает её в почти полную шкалу **ровно на одну итерацию чипа**.

Замерено через движок (логирование уровня и выходного сэмпла в `acquire()`,
точная синхронизация по построению), скорость релиза `0x1E` — она
экспоненциальная, `tvShape()` даёт `exponential = 1`:

```
   idx      t        L      level   vol1    tgt  rel act
   58204  1.31982      0        0  001E     -1   1   0
   58205  1.31984      0        0  001E     -1   1   0  <== щелчок
   58206  1.31986  -4209        0  001E     -1   1   0
   58207  1.31989  -4209        0  001E     -1   1   0  <== щелчок
   58208  1.31991      0        0  001E     -1   1   0
```

Уровень к этому моменту уже **0**, а сигнал прыгает на **−4209** на два
сэмпла и возвращается в 0.

### Почему чинится в платформе, а не в чипе

Чип заморожен (`src/engine/platform/sound/gp/gp.cpp` не трогаем). Зато скорость
**0xBA не экспоненциальная** (`tvShape()` даёт `exponential = 0`, то есть
линейная ветка), и при `level == target` она является неподвижной точкой:
`sum1 = 0`, `shifted = 0`, и уровень с множителем просто остаются на цели.
Поэтому «состояние покоя» любой рампы должно быть `(target<<8)|0xBA`.

### Что сделано

* `pinVolRamp()` / `pinCutRamp()` — как только рампа дошла до цели, регистр
  прижимается к мгновенной скорости **и** уровень записывается ровно в
  `target<<7`.
* `advanceVolChain()` / `advanceCutChain()` — ветка «цепочка закончилась:
  держим последнюю цель» **раньше просто переставала следить за регистром и
  ничего в него не писала** (комментарий обещал «hold at the last target», но
  записи не было), из-за чего экспоненциальная скорость работала вечно. Теперь
  регистр прижимается. То же при переходе на следующую ступень цепочки.
* **Пинить надо с упреждением.** Запись регистра действует только на следующей
  итерации чипа, а глитч происходит на той итерации, которая переносит уровень
  через цель. При быстрой рампе уровень успевает перепрыгнуть цель раньше, чем
  детектор срабатывает (замерено: скорость `0x35` шагает 4 → 0 за одну итерацию
  и всё равно щёлкала). Поэтому запоминается уровень предыдущего вызова и
  пин делается, как только **следующая** итерация чипа достигла бы цели.

### Результат, измерено

| | щелчков из 256 | худший скачок |
| --- | --- | --- |
| было | **150** | 2410 |
| только пин в конце цепочки | 125 | 2413 |
| пин с упреждением на шаг рампы | 15 | 1729 |
| **строгий критерий (скачок > амплитуды сигнала)** | **0** | 0,591 амплитуды |

Оставшиеся 15 байтов (`0xB8/B9/BA`, `0xC8/C9/CA`, … `0xF8/F9/FA`) — **не
глитч**: у всех у них `exponential = 0` (линейная ветка) и `shiftLinear` = 0,
1 или 2, то есть громкость падает до нуля за один-два шага. Это честный
жёсткий срез. Измерено: их скачок никогда не превышает **0,591** от пиковой
амплитуды самого сигнала — глитч же по определению больше неё. Лог для `0xBA`:

```
   31779  0.72061 L=  4688 level= 25600 vol1=00BA tgt=    0 rel=1 act=0
   31780  0.72063 L=  4687 level=     0 vol1=00BA tgt=   -1 rel=1 act=0
   31782  0.72068 L=     0 level=     0 vol1=00BA tgt=   -1 rel=1 act=0
```

Уровень падает 25600 → 0 за один шаг, сигнал 4688 → 0 — ровно амплитуда, без
выброса.

### Регрессия

`chkrelease` **PASS** (0 из 256 глитчей), `chkloop`, `chkfilter`, `chkeffects`,
`chkdsp`, `chkirs`, `chkmacros` — все **PASS**; `probe_fcesample` и
`probe_fceloop` — **EXIT 0**. Замороженный чип `src/engine/platform/sound/gp/gp.cpp`
не тронут (`git diff` пуст).

---

## Задача 12.2 — релиз только на `===`, `OFF` обрезает канал

**Требование пользователя:** «я хочу, чтобы релиз огибающей был только при
===, ноте релиза, а OFF, простой key-off обрезал канал».

В Furnace колонка ноты кодируется так (`src/engine/fileOps/fur.cpp:1983-1998`,
на диске в PATN; в памяти это `DIV_NOTE_OFF=253` / `DIV_NOTE_REL=254` из
`defines.h:53-55`, а в команды плеера их превращает `playback.cpp:802-855`):

| в паттерне | байт на диске | команда |
| --- | --- | --- |
| `OFF` | 180 | `DIV_CMD_NOTE_OFF` |
| `===` | 181 | `DIV_CMD_NOTE_OFF_ENV` |
| macro release | 182 | `DIV_CMD_ENV_RELEASE` |

### Что было, измерено до правки

`test/gp/chkrelease.py`: saw, `volInit=200`, `relEnable=1`, цепочка релиза
`(0,0xF0)` — медленный релиз. Нота в строке 0, событие в строке 4
(t = 0,48 с), RMS в долях от установившегося:

| событие | +60 мс | +300 мс | +1500 мс | что происходило |
| --- | --- | --- | --- | --- |
| `OFF` | 0,9998 | 0,9948 | 0,6586 | **шёл релиз**, голос затухал секундами |
| `===` | 0,9998 | 1,0000 | 1,0029 | **не происходило вообще ничего** |
| нет события | 0,9998 | 1,0000 | 1,0029 | — |

То есть поведение было **ровно обратным** желаемому. Причина в коде:
`DIV_CMD_NOTE_OFF` ставил `keyOff=true`, и `tick()` звал `keyOffChip()`, который
безусловно запускал цепочку релиза. А `DIV_CMD_NOTE_OFF_ENV` делал только
`std.release()` (макросы трекера) и **не ставил** платформенный `keyOff`,
поэтому `===` вообще никогда не доходил до релиза GP.

### Что сделано

* `cutChip(ch)` — жёсткий срез: обе ТВ-ступени громкости ставятся в цель 0 на
  мгновенной скорости `0xBA` и **уровень** пишется ровно 0, после чего снимается
  бит голоса в `voiceMask`. Срез не зависит от того, в какой итерации чипа
  применится запись маски.
* `releaseChip(ch)` — запускает цепочку релиза инструмента, оставляя голос
  включённым, чтобы DPCM продолжал идти под затуханием. Если `relEnable`
  выключен или цепочка пуста — откат к жёсткому срезу, чтобы голос не висел
  вечно включённым.
* `DIV_CMD_NOTE_OFF` → жёсткий срез, релиза нет. `DIV_CMD_NOTE_OFF_ENV`
  → релиз. В `Channel` добавлен флаг `relNote`, по которому `tick()` выбирает
  путь.
* `DIV_CMD_ENV_RELEASE` (macro release, а также note-cut типа 2 «macro
  release») по-прежнему отпускает **только макросы трекера** и релиз GP **не
  запускает** — пользователь просил «только при `===`». Это сознательное
  решение, а не упущение.

### Стало, измерено тем же тестом

| событие | +60 мс | +300 мс | +1500 мс | что происходит |
| --- | --- | --- | --- | --- |
| `OFF` | 0,0390 | **0,0000** | **0,0000** | **канал обрезан мгновенно** |
| `===` | 0,9919 | 0,9287 | **0,6939** | **идёт огибающая релиза** |
| macro release | 0,9998 | 0,9948 | 1,0074 | ничего (только макросы) |

Граничные случаи, тоже измерены:

| случай | +500 мс | вывод |
| --- | --- | --- |
| `OFF` + `relEnable=1` + медленный релиз | 0,0000 | жёсткий срез |
| `OFF` + `relEnable=1` + быстрый релиз `0xBA` | 0,0000 | жёсткий срез |
| `OFF` + `relEnable=0` | 0,0000 | жёсткий срез |
| `===` + `relEnable=1` + медленный релиз | 0,8794 | релиз идёт |
| `===` + `relEnable=1` + быстрый релиз `0xBA` | 0,0000 | мгновенный релиз = срез |
| `===` + `relEnable=0` | 0,0000 | откат к срезу |

### Щелчки остались вылеченными

Полный перебор всех 256 байтов скорости релиза, но теперь релиз запускает
`===` (единственный путь к релизу): **глитчей 0 из 256**, худшее отношение
скачка к пику сигнала **0,591** — столько же, сколько было при запуске через
`OFF`.

### Регрессия

`chkrelease` **PASS** (S1 и S2), `chkloop`, `chkfilter`, `chkeffects`,
`chkdsp`, `chkirs`, `chkmacros` — все **PASS**; `probe_fcesample`,
`probe_fceloop` — **EXIT 0**. Отдельно сделан A/B: 6 демо-модулей amiga и
`test/gp/smoke.fur` отрендерены старым бинарём и новым — **7 из 7 бит-в-бит
совпадают**, правка затрагивает только GP. Падение `chkpan`
(`IndexError: list index out of range`) воспроизводится и на HEAD `d0b4dcd` —
оно существовало до этих правок и ему нужен аргумент командной строки.

## Задача 13. Расширение макроса Cutoff, тултипы макросов и доки по чипу

Пользователь: «так как макрос фильтра не используется если огибающая включена,
можно его расширить до 32000 значений, или сколько там есть. Текст о макросах
можно запихать тултипы макросов. Ну и в самом репозитории доки по чипам и т.д.
есть, можно и их по GP дополнить».

### 13.1 «сколько там есть» — измерено, а не угадано

`probe_cutoffres.cpp` (собирается `build_probe_cutoffres.sh`) гоняет реальный
блок SVF из `src/engine/platform/sound/gp/gp.cpp`:

| величина | значение |
| --- | --- |
| декодирование регистра `TvCutoffLevel` | `coarse=(int8_t)(reg>>8)`, `fine=(reg>>1)&127` |
| коэффициент фильтра | `f = (64*coarse + fine)/8192` |
| частота среза | `fc(n) = fs*asin((n/8192)/2)/pi`, `fs = 24000000/725 = 33103,448 Гц` |
| что выражает регистр | **8256** различных срезов, `n = 0..8255`, 0 … 5564,09 Гц |
| что реально достижимо | **8193**, `n = 0..8192`, 0 … **5517,24 Гц** |
| что давал старый макрос 0..255 | **129** различных частот |

Измерение кольца на настоящем чипе совпадает с формулой в пределах ~1 Гц по
всему диапазону, и **15 из 15 соседних шагов** около `n=4096` измеримо
различны (шаг ≈0,54 Гц).

Почему 8193, а не 8256 — это свойство чипа, а не трекера. Тонкие биты
выживают только при байте скорости огибающей **0x00 (HOLD)**; скорость
**0xBA (INSTANT)** переписывает регистр уровня в `target<<7` на каждой итерации
чипа. HOLD держит poke только пока `levelcur <= target<<7`, а целевой байт
8-битный, значит потолок **255<<7 = 32640**. Измерено: **256 из 256** байтов
скорости держат 32640, и **ни один** не держит ничего выше (значения
32641..32766 стаскиваются к 32640). 63 коэффициента `n=8193..8255` требуют
регистров 32642..32766 и потому недостижимы.

### 13.2 Что сделано

* движок: `setCutoffIndex(ch, index)` пишет `Cutoff=(255<<8)|0x00`, затем
  `CutoffLevel=reg(n)`, где `coarse=n/64`, `fine=n%64` и **обязательная** ветка
  `if (coarse>127) { coarse=127; fine=n-64*127; }` (в чипе `coarse` — `int8_t` и
  128 заворачивается в ноль);
* `Channel::cutHoldReg` хранит СЫРОЙ регистр, новый флаг `cutIndexHeld`
  заставляет `stepEnvelopes()` переутверждать ПАРУ (скорость 0x00 + уровень)
  после итерации key-on чипа — одного уровня мало, key-on оставляет в регистре
  скорости INSTANT;
* формат инструмента: фича GP **версии 6**, байт `cutMacroWide`. Конструктор
  даёт **true** (новые инструменты получают полную шкалу), а `readFeatureGP`
  принудительно ставит **false**, если байта v6 нет, поэтому все существующие
  модули остаются на старой шкале 0..255;
* GUI: пояснительный текст под списком макросов переехал в тултипы самих
  макросов (`FurnaceGUIMacroDesc` получил аргумент `tooltip`), для широкого
  Cutoff добавлен вывод в герцах (`macroHoverGPCutoffHz`), в Roland GP > Filter
  появился переключатель «Cutoff macro scale».

### 13.3 Измерения

`chkcutres.py` — **PASS**:

* **S1** старая шкала не изменилась: 7 из 7 значений звенят там же, где и
  раньше, и вся шкала 0..255 даёт ровно **129** различных срезов;
* **S2** все **33 из 33** точек полной шкалы звенят на частоте, предсказанной
  формулой SVF; худшая ошибка **0,302 Гц** (возбуждение одиночным щелчком,
  окно 0,3..2,6 с);
* **S3** **12 из 12** соседних шагов около `n=4092` измеримо различны;
* **S4** шкалы действительно разные вещи: макрос 128 на старой шкале даёт
  2662,609 Гц, на полной — 81,739 Гц;
* **S5** при включённом «Use envelope» макрос Cutoff **не меняет ничего**
  (WAV бит-в-бит одинаковый), при выключенном — действительно управляет
  фильтром.

`chklegacy.py` — **PASS**: **13 из 13** фикстур со старыми форматами (фича GP
версий v5, v2 и исходный 8-байтовый вариант, включая макросы Cutoff /
Resonance / Volume Ramp) рендерятся **бит-в-бит одинаково** движком из
предыдущего коммита и новым. Нужен второй бинарь:

```sh
git archive HEAD~2 | tar -x -C /tmp/oldtree     # сабмодули скопировать из дерева
cmake -S /tmp/oldtree -B /tmp/oldbuild -DCMAKE_BUILD_TYPE=Release \
      -DWITH_RENDER_OPENGL=OFF -DWITH_RENDER_OPENGL1=OFF
cmake --build /tmp/oldbuild -j2 --target furnace
FURNACE_OLD=/tmp/oldbuild/furnace python3 chklegacy.py
```

### 13.4 Проверено и НЕ подтвердилось

Утверждение «макрос фильтра не используется если огибающая включена» верно
только наполовину. Огибающая действительно владеет регистром среза и макрос
Cutoff при включённом «Use envelope» игнорируется (S5 выше). Но **сам макрос
при этом тикает**: значения 0..8192 в него по-прежнему можно записать, а
диапазон и хранение от флага не зависят. Увеличение числа значений безопасно и
при включённой огибающей — просто оно ни на что не влияет до её выключения.

### 13.5 Документация репозитория

Добавлены `doc/4-instrument/gp.md` (редактор инструмента: вкладки Volume и
Filter, все макросы с диапазонами, объяснение двух шкал Cutoff) и
`doc/7-systems/gp.md` (сам чип, полный список эффектов 11xx–1Axx, поведение
OFF/`===`, лимиты сэмплов, настройки Chip Manager), плюс пункты в обоих
`README.md`. Все числа и имена сверены с исходниками, все ссылки разрешаются.

### 13.6 Переключатель шкалы убран: старые макросы конвертируются при загрузке

По предложению пользователя («почему бы просто не конвертировать макрос
автоматом при загрузке?») переключатель «Cutoff macro scale» удалён: макрос
Cutoff теперь **всегда** читается как индекс коэффициента 0..8192, а значения,
сохранённые в старой шкале 0..255, конвертируются при загрузке в
`DivInstrument::readInsDataNew` (после цикла чанков, рядом с остальными
конверсиями совместимости): уровень `L` → `((L+1)>>1)*64`.

Почему конвертация точная. Старый макрос писал в регистр `L<<7`, что чип
декодирует как `coarse=L>>1`, `fine=(L&1)*64`; числитель коэффициента
`64*coarse+fine` для этого равен ровно `((L+1)>>1)*64` — проверено для всех
256 уровней (проба в `/tmp/conv2.cpp`, формула совпала 256/256). Чётные уровни
и 255 при этом сохраняют **тот же регистр бит-в-бит** (129 значений), нечётные
получают регистр чётного соседа `(k,64)→(k+1,0)` — тот же коэффициент, другая
запись.

Измерено на настоящем блоке SVF (`probe_cutconv.cpp`, собирается
`build_probe_cutconv.sh`, 127 нечётных уровней × 4 демпфирования × оба варианта
фильтра): расхождение между записями `(k,64)` и `(k+1,0)` идёт только через
раздельные фиксированные умножения coarse/fine в чипе; в худшем синтетическом
случае (Q4 + полный шум) это дефазировка свободного кольца, и **та же самая
величина** разделяла соседние legacy-уровни `2k-1` и `2k` всегда — конвертация
не вносит ничего, чего не было.

Измерено в движке (`chklegacy.py` S3, эталон — бинарь с переключателем):
конвертированный нечётный уровень рендерится **бит-в-бит как старый движок
рендерил его чётного соседа** (L=1,3,127,243,253), а от старого рендера самого
нечётного уровня отличается максимум на **0–4 LSB** 16-битного выхода (при
нормальном сигнале — 1 LSB). Остальное неизменно: 13/13 старых фикстур S1
бит-в-бит, `chkcutres` **PASS** (33/33, худшая ошибка 0,302 Гц), вся регрессия
зелёная.

Байт v6 в формате остался, но смысл у него теперь только служебный: при чтении
он говорит «значения на диске уже в полной шкале»; если байта нет или он 0 —
значения legacy и конвертируются один раз при загрузке, после чего инструмент
всегда широкий и сохраняется уже широким. Двойная конвертация невозможна.
