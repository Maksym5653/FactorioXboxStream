# Factorio Xbox 360 Stream (Pocket Foundry ↔ Xbox 360 Aurora)

Комплект з двох програм для гри у Factorio, запущений на телефоні (**Pocket Foundry**), з виводом картинки та керуванням геймпадом на **Xbox 360 (Freeboot / Aurora)**.

## Структура проєкту
- `protocol/` — спільний бінарний протокол (`FX36`: TCP `36000` для MJPEG відео, UDP `36001` для кнопок геймпада та вібрації).
- `xbox360/` — клієнт для Xbox 360 (`.xex` під Aurora, C++ / Direct3D 9 / XInput / XNet).
- `android/pocket-foundry/` — модифікований Pocket Foundry із вбудованим сервером стрімінгу (`XboxStreamServer.kt`).

---

## Крок 1. Збірка `.xex` для Xbox 360 (Aurora)
1. Встановіть на ПК **Visual Studio 2010** та **Xbox 360 SDK (XDK)** (можна на диск `E:\`).
2. Відкрийте `xbox360\FactorioXboxClient.sln` у Visual Studio 2010.
3. Оберіть конфігурацію **Release | Xbox 360** та натисніть **Build Solution (F7)**.
4. У папці `xbox360\Release\` з'явиться файл **`default.xex`**.
5. Відкрийте `xbox360\fx36.ini` і впишіть локальну IP-адресу вашого телефона в Wi-Fi (наприклад, `ip=192.168.1.50`).
6. Через **FileZilla** закиньте обидва файли (`default.xex` і `fx36.ini`) на Xbox 360 в окрему папку, наприклад:
   `Hdd1:\Homebrew\FactorioStream\`
7. В Aurora додайте цю папку в Content Paths (або запустіть `default.xex` через File Manager).

**Комбінація виходу назад в Aurora:** `LB + RB + BACK + START`.

---

## Крок 2. Збірка модифікованого APK Pocket Foundry (Android)
Усі зміни вже внесені в `android/pocket-foundry/`:
- `XboxStreamServer.kt` — захоплює поверхню гри (`PixelCopy` без накладених екранних кнопок), стискає у JPEG (`854x480` @ ~30 FPS) і приймає кнопки/стіки/тригери Xbox 360 по UDP прямо у вбудований `InputBridge` Pocket Foundry (без root!) + повертає вібрацію (Rumble) назад на джойстик Xbox 360.
- При підключенні Xbox 360 екранні кнопки на телефоні автоматично ховаються.

Для збірки APK див. `android/pocket-foundry/docs/building.md` (або через GitHub Actions у вашому форку репозиторію).

---

## Крок 3. Запуск
1. Телефон і Xbox 360 мають бути в **одній локальній Wi-Fi/LAN мережі**.
2. Запустіть Factorio у модифікованому Pocket Foundry на телефоні (сервер автоматично слухає порти `36000`/`36001` і пише IP телефона в лог гри).
3. Переконайтеся, що цей IP прописаний у `fx36.ini` на Xbox 360.
4. Запустіть `default.xex` в Aurora — картинка Factorio з'явиться на телевізорі, а геймпад Xbox 360 (разом із вібрацією) одразу запрацює в грі.
