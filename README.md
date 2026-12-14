# ESP32 Environment Node · عقدة قياس البيئة

مشروع قراءة حرارة ورطوبة ورطوبة تربة باستخدام ESP32، مع بوش فوري ولوحة متابعة ويب بدون سيرفر.

**اللوحة:** <https://aboelyazed21.github.io/esp32-dashboard/>

## المكوّنات

| العنصر | التوصيل |
|---|---|
| DHT11 | Data → GPIO 4 (VCC 3V3، GND) |
| حساس رطوبة التربة | AO → GPIO 34 (Analog)، VCC → GPIO 27 |
| ESP32 Dev Module | USB للتغذية والبرمجة |

GPIO 27 بيشغّل الحساس وقت القراءة بس، عشان الحساس ما يتآكلش وهو نايم.

## طريقة العمل

1. الجهاز بيصحى من الـ deep sleep كل 5 دقايق.
2. بياخد متوسط كذا قراءة من الحساسين.
3. بيبعت القراءة على القنوات اللي عندها مفاتيح في `secrets.h`:
   - **InfluxDB Cloud** — تخزين سلاسل زمنية (line protocol)
   - **ntfy.sh** — بوش + تاريخ رسائل، واللوحة بتقرأ منه
   - **إيميل SMTP** (مكتبة ReadyMail) — تنبيه + ملخص كل ساعة
   - **تليجرام** عن طريق CallMeBot
4. بيرجع ينام تاني. عدّاد الدورات محفوظ في `RTC_DATA_ATTR`، فبيتكمل بعد النوم.

أي قناة مفاتيحها فاضية بتتخطى لوحدها، والدورة بتكمل عادي.

## المكتبات

Arduino IDE → Tools → Manage Libraries:

- **DHT sensor library** (Adafruit)
- **ReadyMail** (mobizt)

## الملفات

```
index.html                                  لوحة المتابعة (GitHub Pages)
firmware/esp32_env_node/esp32_env_node.ino  الفيرموير
firmware/secrets.h                          كل المفاتيح، فاضي ومعلّق بالعربي
```

انقل `esp32_env_node.ino` و `secrets.h` في فولدر اسمه `esp32_env_node` جوه مجلد Arduino، وبعدين املأ `secrets.h` وارفع الكود.

## القيم اللي لازم تظبطها

- `WIFI_SSID` / `WIFI_PASSWORD`
- `SMTP_SENDER` + `SMTP_APP_PASSWORD` (App Password مش باسورد الحساب) + `MAIL_TO`
- `INFLUXDB_URL` / `INFLUXDB_ORG` / `INFLUXDB_BUCKET` / `INFLUXDB_TOKEN`
- `TELEGRAM_USER` بعد تفعيل CallMeBot
- `NTFY_TOPIC` جاهز ومش سر، سايبه زي ما هو عشان اللوحة تشتغل من أول مرة

معايرة التربة: عدّل `SOIL_RAW_DRY` و `SOIL_RAW_WET` في أول الفيرموير على قراءة حساسك في الهوا وفي كوباية مية.

## اللوحة

صفحة HTML واحدة، عربي RTL، mobile-first، بدون سيرفر وبدون توكن: بتقرأ `ntfy.sh/<topic>/json?poll=1` مباشرة من المتصفح (ntfy بيسمح بـ CORS للقراءة). بتتحدّث كل دقيقة، وبترسم آخر 24 قراءة.
