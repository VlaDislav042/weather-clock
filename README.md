# Часовник с времето (HU-061 / ESP-01S)

Собствен софтуер за комплекта **HU-061 „Weather forecast clock“**: ESP-01S (ESP8266, 1 MB) и 0.96" OLED екран 128×64 (SSD1306).

*Custom firmware for the HU-061 weather clock kit (ESP-01S + 0.96" SSD1306 OLED). Bulgarian UI; see the English summary at the end.*

## Какво може

- **1 до 5 екрана**, всеки със свой град: ден, дата, час и температура, с местното време на града
- **Изглед с времето** за всеки екран: иконка (слънце, луна, облаци, дъжд, сняг, мъгла, гръмотевици) и голяма температура
- Показване на един избран екран или **редуване** през N секунди
- **Тъмна и светла тема**, 12/24-часов формат (AM/PM), нощно затъмняване
- **Защита от прегаряне** на OLED екрана: картината се измества с 1–2 пиксела на всеки 3 минути
- **Уеб приложение** на самия часовник (`http://<IP на часовника>/`)
- **Управление отвсякъде** през GitHub Pages и MQTT брокер (EMQX Cloud Serverless), с криптирана връзка (TLS)
- **Ъпдейти по Wi-Fi** на две стъпки (`update.py`)

Данните за времето и търсенето на градове са от [Open-Meteo](https://open-meteo.com/): безплатно, без ключ.

## Как работи управлението отвсякъде

```
приложение (GitHub Pages, https)  ──wss──►  MQTT брокер (EMQX Cloud Serverless)  ◄──TLS──  часовник
```

- Страницата е публична, но без потребител и парола за брокера не може да управлява нищо. Данните за вход се пазят само в браузъра.
- Часовникът проверява сертификата на брокера (DigiCert Global Root G2 за EMQX Cloud, плюс ISRG Root X1; `include/ca_cert.h`).
- Теми: `weatherclock/state` (състояние, retained), `weatherclock/online`, `weatherclock/cmd`, `weatherclock/reply`.

### Настройка

1. Безплатен акаунт в [EMQX Cloud](https://cloud-intl.emqx.com/) → **EMQX Broker → New → Serverless**, Spend Limit **0** (безплатната квота: 1 млн. минути връзка и 1 GB/месец). После **Access Control → Authentication**: двама потребители, напр. `clock` и `app`.
2. Локалното приложение на часовника → **Управление отвсякъде**: адрес на кластера, потребител и парола **за часовника** → Запази.
3. Отвори страницата в GitHub Pages и влез с адреса на брокера и потребителя **за приложението** (портове: 8883 за часовника, 8084 за приложението).

## Компилиране и качване

Нужни са Python и [PlatformIO](https://platformio.org/) (`pip install platformio`).

1. Копирай `include/secrets.example.h` като `include/secrets.h` и сложи своя парола за ъпдейтите.
2. **Първото качване** е с USB програматор за ESP-01 (CH340/FT232 с автоматичен режим за качване): модулът се вади от часовника и се слага в програматора.
   ```bash
   python -m platformio run -e usb -t upload
   ```
   (портът е в `platformio.ini`, `upload_port`)
3. **Следващите ъпдейти** са по Wi-Fi, без да се вади модулът:
   ```bash
   python update.py 192.168.0.7
   ```
   Пълният софтуер (~575 KB) не се събира два пъти в 1 MB памет, затова `update.py` първо качва малък „преходен“ софтуер (`src/loader/`), а след него пълния.

Уеб приложението е в `web/index.html`. При компилиране `gen_webapp.py` го компресира (gzip) в `include/webapp.h` за часовника и го копира в `docs/index.html` за GitHub Pages.

## Хардуер

| Пин на ESP-01S | Свързан към |
|---|---|
| GPIO0, GPIO2 | OLED SDA/SCL (софтуерът сам разпознава реда) |
| RX (GPIO3) | бутон KEY1 (кратко: следващ екран, задържане 3 сек: Wi-Fi настройка) |

При първо пускане (или ако няма Wi-Fi) часовникът отваря мрежа **WeatherClock**: настройката е на `http://192.168.4.1`.

---

## English summary

Firmware for the HU-061 weather clock kit: 1–5 city screens (time, date, temperature; optional weather view with icons), dark/light theme, 12/24 h, OLED burn-in protection, a web app served by the clock, remote control from anywhere through GitHub Pages + MQTT over TLS (EMQX Cloud Serverless, free tier), and two-step over-the-air updates (`update.py`) because the firmware is larger than half of the 1 MB flash. Build with PlatformIO; copy `include/secrets.example.h` to `include/secrets.h` first.
