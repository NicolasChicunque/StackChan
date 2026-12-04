# RFC: Autonomía y Configuración Unificada en StackChan (Robot + Portal Web)

* **Author:** Nicolas Chicunque
* **Date:** 2026-12-02
* **Status:** Draft RFC (Ideation complete; ready for feedback prior to formal design)

> **Nota sobre la revisión:** Síntesis elaborada tras inspección directa del firmware en `firmware/` y análisis multi-lente en contexto aislado (`egm-synthesizer`). La ejecución paralela de los 7 subagentes Goldfish independientes no pudo completarse por límite de cuota (`RESOURCE_EXHAUSTED 429`).

---

## Overview

El objetivo es eliminar por completo la dependencia de la aplicación móvil oficial **StackChan World** (BLE + nube de M5Stack) y ofrecer una experiencia cercana a la de un teléfono Android para usuarios sin conocimientos técnicos:

1. **Modelo de almacenamiento híbrido (autonomía sin SD + expansión con SD):**
   * **Núcleo operativo en NVS interno (obligatorio, funciona sin microSD):** guarda las credenciales esenciales para que el robot arranque, se conecte y opere fuera de la caja (`Wi-Fi`, nombre del robot, brillo, volumen, zona horaria, estilo de avatar, barra superior, visibilidad de apps, origen de `APP.CENTER`, API key de Gemini, voz/pitch/wake, preset de personalidad + prompt corto acotado, y TVs emparejadas). Todo protegido por un envoltorio NVS seguro y topes estrictos dentro de los `16 KB` de [`firmware/partitions.csv`](../../firmware/partitions.csv#L3).
   * **Capa extendida y multimedia en microSD `/sd/` (opcional, bajo un gestor único con mutex):** almacena música `.mp3`/`.wav`, avatares personalizados y `320×240`, modelos offline de voz, listas extensas (muchas emisoras, webhooks, prompts largos) y respaldos exportados/importados manualmente desde el portal web. La falta de tarjeta SD nunca bloquea el arranque ni la configuración básica; simplemente muestra un aviso claro cuando se abre una función que requiere archivos pesados o formato FAT32.
2. **Dos superficies complementarias según la fricción:**
   * **Pantalla `320×240` del robot (`SETUP`):** ajustes rápidos e inmediatos sin teclado completo, más un acceso principal a `Web Setup (QR)`.
   * **Portal Web centralizado bajo demanda:** SoftAP cautivo + QR cuando no hay Wi-Fi, y servidor HTTP local + QR desde `SETUP -> Web Setup` cuando ya existe red (apagado al salir).
3. **`VOICE` como asistente central:** absorbe progresivamente las capacidades que hoy duplican `GEMINI` y `MCP` y orquesta el resto de apps compatibles mediante `IVoiceSkill`, usando el nombre del robot y la personalidad configurados en el registro central.

---

## Analysis

### 1. Hallazgos críticos verificados en el repositorio

* **Partición `nvs` de 16 KB y riesgo de pánico por `ESP_ERROR_CHECK`:**
  En [`firmware/partitions.csv`](../../firmware/partitions.csv#L3), `nvs` mide `0x4000` (16 KB = 4 sectores; reservando 1 página para compactación quedan **378 entradas de 32 bytes** compartidas entre Wi-Fi, audio, display, `app_voice`, `app_gemini`, `gemini_live`, `app_tv`, `alarm_clock`, `music_player`, `app_speaker`, `app_mcp`, `xiaozhi` y apps de Labs). Además, [`firmware/xiaozhi-esp32/main/settings.cc`](../../firmware/xiaozhi-esp32/main/settings.cc#L15-L104) ejecuta `ESP_ERROR_CHECK(...)` sobre `nvs_commit`, `nvs_set_str`, `nvs_set_i32` y `nvs_set_u8`: si `nvs` se llena (`ESP_ERR_NVS_NOT_ENOUGH_SPACE`), el firmware **aborta y entra en bucle de reinicio**.
* **Portal AP cautivo disponible pero desactivado:**
  `78__esp-wifi-connect` ya compila `WifiManager`, `SsidManager` (hasta 10 redes en el namespace `"wifi"`, [`ssid_manager.cc`](../../firmware/managed_components/78__esp-wifi-connect/ssid_manager.cc#L8-L110)) y `WifiConfigurationAp` (con reintentos ante *802.11 Comeback Time* en [`wifi_configuration_ap.cc`](../../firmware/managed_components/78__esp-wifi-connect/wifi_configuration_ap.cc#L696-L735)). Hoy [`firmware/sdkconfig.defaults`](../../firmware/sdkconfig.defaults#L12-L13) desactiva `CONFIG_USE_HOTSPOT_WIFI_PROVISIONING`, y [`stackchan.cc`](../../firmware/main/hal/board/stackchan.cc#L695-L699) redirige a `requestAppSetup()` → [`connectivity.cpp`](../../firmware/main/apps/app_setup/workers/connectivity.cpp#L21-L185) (BLE + QR de *StackChan World*). Además conviven dos pilas Wi-Fi (`WifiManager` y `StackChanWifiStation` en [`hal_ble.cpp`](../../firmware/main/hal/hal_ble.cpp#L351-L450)).
* **Montaje duplicado de microSD en `SPI3_HOST` y lecturas que pisan NVS:**
  Hoy [`community_helpers.h`](../../firmware/main/apps/common/community_helpers.h#L68-L132), [`assets.cpp`](../../firmware/main/assets/assets.cpp#L57-L109) y [`app_gemini.cpp`](../../firmware/main/apps/app_gemini/app_gemini.cpp#L571-L633) montan `/sd` por separado (`SPI3_HOST`, `GPIO_NUM_4`, solo FAT32). Además, `AppGemini` ([`app_gemini.cpp`](../../firmware/main/apps/app_gemini/app_gemini.cpp#L731-L742)) y `TvRemoteService` ([`tv_remote_service.cpp`](../../firmware/main/apps/common/tv_remote_service.cpp#L681-L700)) leen `/sd/config/*.txt` al abrirse y sobreescriben o mezclan datos sobre NVS. Si la SD va a usarse desde `Web Setup` para importar/exportar o guardar listas extendidas, se requiere un único servicio `/sd` protegido con mutex para evitar carreras y corrupción FAT32.
* **Namespaces duplicados, `Account` acoplado a la nube e índices fijos en reinicios:**
  `AppVoice` ([`app_voice.cpp`](../../firmware/main/apps/app_voice/app_voice.cpp#L46-L47)) usa `"app_gemini"` y `"app_voice"`, mientras `AppGemini` ([`app_gemini.cpp`](../../firmware/main/apps/app_gemini/app_gemini.cpp#L52-L58)) usa `"gemini_live"`. `Account` vive dentro de [`app_setup.cpp`](../../firmware/main/apps/app_setup/app_setup.cpp#L123-L130) atado a [`hal_account.cpp`](../../firmware/main/hal/hal_account.cpp#L159-L261). Por otro lado, `requestWarmReboot(...)` usa índices fijos en [`app_setup.cpp`](../../firmware/main/apps/app_setup/app_setup.cpp#L215), [`hal_app_setup.cpp`](../../firmware/main/hal/hal_app_setup.cpp#L25) y [`app_voice.cpp`](../../firmware/main/apps/app_voice/app_voice.cpp#L347), lo cual falla si cambia el orden de apps en el launcher.
* **Puerto `:80` y RAM interna:**
  `AppGemini`, `MusicWifiService`, `SpeakerWifiService` y `AppMcp` usan `:80` solo mientras esa app está abierta ([`app_gemini.cpp`](../../firmware/main/apps/app_gemini/app_gemini.cpp#L1844), [`music_wifi_service.cpp`](../../firmware/main/apps/app_music_player/music_wifi_service.cpp#L607), [`speaker_wifi_service.cpp`](../../firmware/main/apps/app_speaker/speaker_wifi_service.cpp#L374), [`app_mcp.cpp`](../../firmware/main/apps/app_mcp/app_mcp.cpp#L1155)). El portal `Web Setup` sigue la misma regla (solo activo bajo demanda y detenido con `httpd_stop()` al salir), ejecutándose con pila en SRAM interna (nunca PSRAM durante escrituras flash/NVS).

### 2. Decisiones resueltas y transformaciones de diseño

1. **Modelo híbrido sin matar NVS ni bloquear usuarios sin microSD:**
   * **Presupuesto estricto en NVS (sin tocar `partitions.csv` para no romper OTA):**
     * Wrapper seguro de escritura NVS que retorna `bool` / error legible en lugar de llamar `ESP_ERROR_CHECK`.
     * Escritura dispersa (*sparse*): nunca guardar en NVS claves que conservan su valor por defecto.
     * Consolidación de `"app_gemini"` + `"gemini_live"` en un único esquema `"voice"`.
     * Topes concretos en NVS: `robot_name` (max 24 chars), `personality_preset` (entero) + prompt corto en NVS (max 400 chars), máximo 4–5 redes en `SsidManager`, límite acotado en `learned_apps` de `app_tv`, y medidor de ocupación (`used_entries / total_entries`) visible en `Web Setup`.
   * **Rol limpio de la microSD (opcional y explícito):**
     * **Cero sobreescritura silenciosa:** NVS manda para el núcleo operativo; si hay un `/sd/config/*.txt` legado, solo se importa bajo acción explícita del usuario en `Web Setup` (`"Importar desde SD"`) o como semilla única si la clave no existe en NVS.
     * **Expansión sin saturar NVS:** listas grandes (emisoras de radio, accesos de apps TV, webhooks de `HOME`/`DECK`), prompts extensos (>400 chars) y archivos `.txt`/JSON de respaldo viven en `/sd/` bajo un gestor único con mutex (`SdStorageService`).
     * Si el usuario inserta una tarjeta exFAT o sin formato compatible, la UI informa claramente el requisito FAT32 sin afectar Wi-Fi ni voz básica.
2. **Seguridad mínima sin fricción para red doméstica (independiente de NVS o SD):**
   * Almacenar datos en la SD no protege el tráfico HTTP local. Por eso:
     * **Secretos `write-only`:** `GET /api/schema` nunca devuelve la `api_key` ni contraseñas Wi-Fi en claro; solo indica `"api_key_set": true` con vista enmascarada.
     * **Token efímero en el QR:** cada apertura de `Web Setup` genera un token corto embebido en la URL del QR (`http://<ip>/?t=XXXXXX`). Quien escanea la pantalla del robot entra directo sin contraseñas; las peticiones `POST` sin token quedan bloqueadas (con botón de 1 toque en pantalla para autorizar si alguien entra escribiendo `http://stackchan.local/` a mano).
3. **Escalabilidad para futuras apps sin inflar Flash (`ota_0 = 0x4f0000`):**
   * Un registro declarativo en C++ (`ConfigRegistry`) permite que cada app compilada (`#if STACKCHAN_ENABLE_APP_*`) registre su sección y campos; una única SPA comprimida (`setup.html.gz`) lee `GET /api/schema` y genera todas las secciones dinámicamente sin duplicar HTML ni romper compilaciones modulares.
4. **Provisionamiento autónomo SoftAP vs cambio de Wi-Fi en vivo:**
   * En primer arranque o pérdida de red, SoftAP + portal cautivo mantiene el portal abierto hasta que el usuario pulsa `"Guardar y terminar"` (evitando que iOS/Android cierren el navegador antes de configurar `VOICE`), e incluye un botón **"Usar sin conexión"** para entrar al launcher sin Wi-Fi.
   * En cambio de Wi-Fi desde LAN (`STA`), el servidor responde HTTP `200` antes de desconectar, conserva la red previa como respaldo en `SsidManager` y muestra el resultado en el LCD `320×240`, volviendo a SoftAP si la nueva red falla.

---

## Goals vs. Non-Goals

* **In-Scope Goals:**
  * Eliminar por completo la dependencia de *StackChan World* y el bloqueo `isAppConfiged()` ligado a BLE.
  * Unificar la gestión Wi-Fi sobre `WifiManager` / `SsidManager` con SoftAP cautivo + QR sin red y servidor web local bajo demanda desde `SETUP -> Web Setup`.
  * Implementar `ConfigRegistry` bajo un modelo híbrido: núcleo operativo completo en NVS seguro con topes estrictos + expansión de medios/listas largas/respaldos en microSD gestionada con mutex.
  * Proteger el portal local con secretos `write-only` y token efímero en el QR, sin login ni contraseñas para el usuario.
  * Unificar ajustes de `VOICE` y `GEMINI`, exponer `robot_name` y `personality` (`preset` + texto acotado) al sistema y a `AppVoice::send_setup_message()`, y resolver `requestWarmReboot` por nombre/ID de app.
* **Out-of-Scope Non-Goals:**
  * Exigir tarjeta microSD obligatoria para usar Wi-Fi, nombre del robot o `VOICE` básico.
  * Incrustar `AI.AGENT` (XiaoZhi) dentro de `VOICE` ([`main.cpp`](../../firmware/main/main.cpp#L133-L144) destruye Mooncake al lanzarlo; queda aislado aprovechando solo Wi-Fi/SoftAP compartidos).
  * Pipelines multi-LLM (`Claude`, `ChatGPT`) o rediseño de `APP.CENTER` hacia tienda dinámica en esta fase.
  * Servidor HTTP corriendo 24/7 en segundo plano.

---

## Alternatives Weighed

* **Exigir microSD FAT32 para toda configuración (excepto Wi-Fi):** descartado tras evaluar el impacto en usuarios sin conocimientos técnicos (tarjetas >32 GB en exFAT, bloqueos sin tarjeta, riesgo de corrupción FAT32 al apagar) a favor del modelo híbrido.
* **Guardar todo ilimitadamente en NVS sin microSD:** descartado por el tope duro de 378 entradas en `16 KB` (`partitions.csv`) y el riesgo de pánico en `settings.cc`.
* **Teclado `lv_keyboard` en `320×240` para textos largos:** descartado por mala ergonomía táctil; reservado el LCD para ajustes rápidos y lanzamiento de QR.
* **Protección "por estar en microSD" sin token ni enmascarado HTTP:** descartado porque el riesgo en LAN ocurre en la capa HTTP, no en el soporte físico.
* **Ampliar `nvs` en `partitions.csv` o mantener HTML separado por app:** descartados para preservar compatibilidad OTA en `APP.CENTER` y cumplir DRY con `ota_0`.

---

## Key Decisions & Staging for Next Steps

1. **Modelo de almacenamiento acordado:** Híbrido con NVS como fuente única del núcleo operativo (con wrapper sin `ESP_ERROR_CHECK`, escritura dispersa y topes estrictos) + `SdStorageService` único con mutex para medios, listas extensas y respaldo/importación manual en `/sd/`.
2. **Seguridad acordada para `Web Setup`:** portal bajo demanda (`httpd_stop()` al salir), secretos `write-only` nunca devueltos en claro por HTTP y token efímero dentro del QR.
3. **Secuencia sugerida para `/egm-draft`:**
   * Paso A: Wrapper NVS seguro + `ConfigRegistry` + consolidación `VOICE`/`GEMINI` + `SdStorageService` + `requestWarmRebootByName`.
   * Paso B: `WebSetupService` (SoftAP cautivo + LAN HTTP + SPA `setup.html.gz` guiada por `/api/schema` + flujo offline).
   * Paso C: Paridad `VOICE` sobre `GEMINI` (`robot_name`, personalidad, `pitch_pct`, `mic_sens`, `speak_move`, `google_search`) y reorganización de `AppSetup`.
