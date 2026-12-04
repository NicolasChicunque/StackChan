# Autonomía y Configuración Unificada en StackChan (Robot + Portal Web)

*   **Author:** Nicolas Chicunque
*   **Status:** Approved
*   **Date:** 2026-12-02

--------------------------------------------------------------------------------

## Overview

Este diseño reemplaza la dependencia de la aplicación móvil oficial **StackChan World** (BLE + nube de M5Stack) y de archivos manuales en tarjeta microSD por un sistema de configuración autónomo en dos superficies: controles táctiles locales en pantalla (`SETUP`) y un portal web servido bajo demanda mediante código QR (en SoftAP cautivo sin Wi-Fi previo o en la red local tras asociarse).

El almacenamiento adopta un modelo híbrido: los parámetros esenciales residen en la partición interna NVS bajo topes estrictos de entradas y manejo recuperable de errores, mientras que una microSD FAT32 opcional cubre multimedia, listas extensas y respaldos JSON portables. Sobre esa base, `VOICE` pasa a ser el asistente principal consumiendo la identidad global del robot y su personalidad desde un registro unificado.

### Contexto de plataforma y terminología

*   **HAL y Mooncake:** `firmware/main/hal/` encapsula hardware, red y almacenamiento sobre **Mooncake**, el gestor de ciclo de vida en `firmware/main/main.cpp` que registra todas las apps compiladas antes de abrir `AppLauncher`. Un *warm reboot* reinicia el dispositivo guardando el nombre de la app destino para abrirla de inmediato al arrancar.
*   **Apps integradas y exclusividad de puerto `:80`:** La *Community Suite* incluye `VOICE`, `GEMINI`, `MCP`, `MUSIC`, `SPEAKER`, `TV` y `APP.CENTER`. `GEMINI`, `MCP`, `MUSIC` y `SPEAKER` levantan servidores HTTP locales en `:80` cuando están activas. `VOICE` absorbe capacidades de `GEMINI` compartiendo el mismo bloque de configuración mientras `GEMINI` permanece visible por defecto en el launcher (`hal_toggles`) para integraciones con `MCP`. En `TV`, *learned apps* corresponde a los accesos rápidos aprendidos y guardados por el servicio remoto.
*   **`AI.AGENT` (`XiaoZhi`):** Asistente independiente (`firmware/xiaozhi-esp32/`) que destruye las instancias de Mooncake al iniciarse y opera con su propia pila de red (`WifiBoard`) y wrapper NVS (`firmware/xiaozhi-esp32/main/settings.cc`).
*   **`78__esp-wifi-connect` y *802.11 Comeback Time*:** Componente gestionado que provee la máquina de estados Wi-Fi (`WifiManager`), historial de redes (`SsidManager`), portal SoftAP (`WifiConfigurationAp`) y DNS cautivo (`DnsServer`), incluyendo reintentos frente al rechazo temporal *802.11 Comeback Time* de algunos routers.
*   **Compilación modular y herramientas de desarrollo:** `./scripts/fast_build.ps1` selecciona packs mediante flags de compilación (`suite` por defecto, `labs` experimental desactivado por defecto o apps individuales). `./firmware/sim/run_sim.ps1` lanza el simulador de escritorio LVGL + SDL2 y `firmware/tests/` ejecuta pruebas unitarias C++ en host. No se añade `espressif/mdns` (ausente en `firmware/main/idf_component.yml`) para conservar RAM/Flash y evitar fallos `.local` en Android y redes domésticas; todo acceso web usa QR + IP numérica.

## The Problem

En el estado actual del firmware, el usuario enfrenta cuatro limitaciones técnicas directas al inicializar o personalizar el robot:

1. **Dependencia obligatoria de app móvil y nube externa:** `WifiSetupWorker` y `M5StackCoreS3Board::StartWifiConfigMode()` bloquean la configuración Wi-Fi 2.4 GHz detrás de *StackChan World* (BLE y cuenta M5Stack), aun cuando `78__esp-wifi-connect` ya forma parte del binario compilado.
2. **Identidad acoplada y configuración de voz fragmentada:** el nombre del dispositivo solo se obtiene desde servidores M5Stack (`Account`), las instrucciones base de `VOICE` y `GEMINI` están fijadas en binario, y los ajustes de Gemini viven repartidos entre distintos namespaces NVS (`app_gemini`, `gemini_live`, `app_voice`).
3. **Barrera entre entrada táctil en `320×240` y microSD obligatoria:** la pantalla de 2 pulgadas reduce teclas completas a ~28 px (no apto para contraseñas WPA2, claves API o prompts extensos), mientras que exigir edición de archivos `.txt` en microSD bloquea a usuarios sin tarjeta FAT32 y sobreescribe cambios en NVS en silencio cuando coexisten ambos orígenes.
4. **Riesgo de pánico por agotamiento de NVS:** la partición `nvs` en `partitions.csv` mide 16 KB (`378` entradas útiles compartidas por todo el sistema) y la clase `Settings` (`firmware/xiaozhi-esp32/main/settings.cc`) junto con `SsidManager` invocan abortos fatales ante fallos de espacio, provocando bucles de reinicio en lugar de errores recuperables.

## Goals

*   **Autonomía de primer arranque:** permitir configurar Wi-Fi 2.4 GHz, API key de Gemini, nombre del robot y modo sin conexión (`"Use Offline"`) directamente desde el robot y su portal web local.
*   **Operación íntegra en NVS sin microSD:** garantizar arranque, conexión Wi-Fi, respuesta personalizada en `VOICE`, ajustes de sistema, emisoras básicas de radio y controles de `TV` usando solo memoria interna NVS, degradando con avisos claros ante ausencia de tarjeta o formato no FAT32.
*   **Portal web modular y bajo demanda:** servir un único portal web por sección activa al abrir aprovisionamiento o `SETUP -> Web Setup`, cerrando servidor HTTP y DNS al salir para liberar memoria y puerto `:80`.
*   **Presupuesto NVS acotado y tolerancia a fallos:** consolidar ajustes en bloques compactos dentro de NVS manteniendo el estado base en **≤ 210 / 378 entradas** y sustituyendo abortos fatales de escritura por errores recuperables.
*   **Privacidad doméstica y transición por nombre:** proteger secretos guardados como solo escritura (`write-only`), autorizar mutaciones en red local mediante sesión QR efímera y reemplazar índices numéricos de reinicio por búsqueda por nombre de app.

## Non-Goals

*   **Sin microSD ni cuenta externa requeridas:** ni tarjeta microSD ni *StackChan World* serán requisito para inicializar, conectar al Wi-Fi o personalizar al asistente principal.
*   **Sin teclado táctil completo en `320×240`:** no se implementará teclado QWERTY LVGL para credenciales o prompts largos en la pantalla del robot.
*   **Sin `AI.AGENT` (`XiaoZhi`) dentro de `VOICE` ni nuevos backends LLM:** `AI.AGENT` permanece aislado por incompatibilidad con el ciclo de vida de Mooncake, y no se incorporan pipelines multi-LLM adicionales (`Claude`, `ChatGPT`) en esta entrega.
*   **Sin migración de apps experimentales de *Community Labs*:** las 12 apps desactivadas por defecto en `firmware/main/CMakeLists.txt` (`app_home`, `app_deck`, `app_calendar`, `app_trakt`, `app_nfc`, `app_sentinel`, etc.) conservan en esta versión su carga actual desde `/sd/config/*.txt`, dejando el registro extensible para una entrega posterior.
*   **Sin cambios en `partitions.csv`, mDNS ni servidor 24/7:** no se alteran offsets de flash para preservar compatibilidad OTA de `APP.CENTER`, no se integra `espressif/mdns` y el portal web nunca permanece abierto en segundo plano.

## Critical User Journeys (CUJs)

### CUJ 1: Primer encendido de fábrica sin app móvil ni microSD

*   **Given**: El robot arranca recién flasheado, sin redes Wi-Fi guardadas, sin cuenta externa vinculada y sin tarjeta microSD insertada.
*   **When**: El sistema detecta ausencia de conectividad inicial y presenta en pantalla `320×240` el código QR del SoftAP temporal y el botón `"Use Offline"`.
*   **Then**:
    *   Si el usuario pulsa `"Use Offline"`, el sistema registra modo sin conexión persistente, apaga el SoftAP y entra al launcher operativo para funciones locales sin volver a forzar el aprovisionamiento en siguientes reinicios hasta que el usuario solicite red en `SETUP`.
    *   Si el usuario escanea el QR del SoftAP abierto, su teléfono se asocia y abre automáticamente el portal web cautivo sin descarga previa ni inicio de sesión adicional.
    *   Tras completar Wi-Fi 2.4 GHz y ajustes opcionales (`robot_name`, API key y personalidad) y pulsar `"Save & Finish"`, el portal guarda primero los ajustes generales en NVS, verifica las credenciales Wi-Fi manteniendo vivo el SoftAP hasta confirmar éxito, apaga SoftAP/portal y pasa al launcher con el robot conectado.

### CUJ 2: Editar identidad, personalidad de `VOICE` o emisoras en red local

*   **Given**: El robot está conectado al Wi-Fi doméstico y el usuario requiere editar textos o listas largas.
*   **When**: El usuario abre `SETUP -> Web Setup`, escanea el QR de sesión mostrado en pantalla (o abre la IP numérica mostrada y pulsa `"Authorize Browser"` en pantalla), edita los ajustes y al terminar pulsa `"Close"`.
*   **Then**:
    *   Las lecturas del portal nunca devuelven claves API ni contraseñas Wi-Fi en texto plano; las mutaciones validan el token efímero de sesión de red local y el presupuesto NVS antes de persistir.
    *   Los cambios se aplican de inmediato en memoria y NVS sin reiniciar el dispositivo.
    *   Al pulsar `"Close"`, el servidor HTTP se detiene por completo liberando puerto `:80` y RAM, y al abrir `VOICE` el asistente ya usa el nombre y personalidad actualizados.

### CUJ 3: Cambio de red Wi-Fi en caliente con contraseña errónea o red 5 GHz

*   **Given**: El usuario está editando ajustes en `SETUP -> Web Setup` desde la red Wi-Fi actual y solicita cambiar a otra red inválida o de 5 GHz.
*   **When**: Envía el nuevo SSID y contraseña desde la pestaña Wi-Fi del portal.
*   **Then**:
    *   El robot confirma la recepción de la orden al navegador antes de cortar el enlace activo y muestra el progreso de prueba en vivo en la misma vista de pantalla `320×240`.
    *   La red anterior permanece almacenada como respaldo mientras se prueba la nueva asociación.
    *   Si la nueva red falla tras la ventana de verificación, el robot no queda incomunicado: restaura la red previa o transiciona de forma reactiva en la misma pantalla al modo SoftAP cautivo con aviso explícito del fallo.

### CUJ 4: Uso con microSD opcional (FAT32 vs exFAT / sin tarjeta)

*   **Given**: El usuario opera `Web Setup`, `SETUP -> Advanced`, `MUSIC`, `VOICE` o avatares con o sin tarjeta microSD insertada.
*   **When**: Ejecuta `"Import from microSD"`, `"Export to microSD"`, o abre multimedia dependiente de tarjeta estando vacía o formateada en exFAT.
*   **Then**:
    *   Con tarjeta FAT32, un único gestor sincronizado por mutex realiza lectura/escritura atómica del respaldo JSON unificado o de la importación manual sin conflictos SPI3 con otras apps.
    *   Sin tarjeta o ante formato exFAT, toda configuración esencial en NVS permanece intacta y la UI informa que la función extendida requiere microSD FAT32, manteniendo intacto el resto del sistema.

## Technical Plan (Architecture)

La arquitectura separa tres capas dentro de HAL y las aplicaciones: almacenamiento seguro (`SafeNvs` + `SdStorageService`), registro central de secciones (`ConfigRegistry`) y portal web bajo demanda integrado sobre la pila Wi-Fi existente (`WebSetupService` + SPA gzip).

```text
+-----------------------------------------------------------------------+
|                       Superficies de Control                          |
|                                                                       |
|  [Pantalla 320x240: SETUP]            [Navegador Celular / PC]        |
|  - Brillo, Volumen, Avatar, TZ        - SoftAP cautivo (QR Wi-Fi)     |
|  - Selector Wi-Fi y ajustes rapidos   - LAN HTTP :80 (QR + IP)        |
|  - Web Setup unificado                - SPA comprimida bajo demanda   |
+------------------+----------------------------------+-----------------+
                   |                                  | Estado/Config JSON
                   |                                  | + Token sesion LAN
                   v                                  v
+-----------------------------------------------------------------------+
|            WebSetupService (Sobre WifiManager / Solo bajo demanda)    |
|  - Delega SoftAP, DNS y reintentos a WifiManager / WifiConfigurationAp|
|  - Marshaling de NVS/SD hacia tarea con stack en SRAM interna         |
|  - Secretos write-only; cierre total de HTTP/DNS al salir o inactivo  |
+----------------------------------+------------------------------------+
                                   |
                                   v
+-----------------------------------------------------------------------+
|               ConfigRegistry (Esquema Central en HAL)                 |
|  Secciones globales: device, wifi, app_center, apps                   |
|  Secciones por app compilada: voice, tv, music                        |
+--------------------+--------------------------------+-----------------+
                     |                                |
        Núcleo (siempre en NVS)          Extensión / Respaldo (opcional)
                     v                                v
+------------------------------+      +---------------------------------+
| SafeNvs (16 KB / 378 entr.)  |      | SdStorageService (HAL + Mutex)  |
| - Sin abortos fatales (panic)|      | - FAT32 /sd/ único punto montaje|
| - Blobs compactos por dominio|      | - Backup JSON e import manual   |
| - Historial Wi-Fi <= 5 redes |      | - Prompts/listas largas         |
+------------------------------+      +---------------------------------+
```

### 1. Capa de Almacenamiento Seguro (`SafeNvs` y `SdStorageService`)

*   **Wrapper `SafeNvs`:** envuelve el almacenamiento interno reemplazando los abortos fatales de escritura actuales en la pila heredada y en la persistencia Wi-Fi por códigos de error verificables. Implementa:
    *   *Empaquetado compacto por dominio y limpieza sparse:* cada dominio agrupa sus parámetros no secretos en un único registro compacto en lugar de fragmentar docenas de claves individuales, y borra entradas cuando vuelven a valores por defecto.
    *   *Medidor global y límite preventivo:* consulta la ocupación global de toda la partición `nvs` antes de confirmar cambios y devuelve error de espacio recuperable si se alcanza el umbral, notificando en pantalla/web sin reiniciar.
*   **Servicio único `SdStorageService` en HAL:** consolida el montaje/desmontaje de la ranura microSD FAT32 en un único punto protegido por mutex global compartido por apps, assets y tienda. Si no hay tarjeta o no es FAT32, devuelve estado legible sin afectar a NVS.
*   **Formato único de respaldo e importación manual:** se elimina toda carga automática silenciosa de archivos `.txt` heredados desde `/sd/` al arrancar o abrir apps. Existe un único esquema JSON canónico para descarga/subida vía navegador y para exportación/importación sobre microSD, además de una acción directa `"Import from microSD"` en `SETUP` para importar tarjeta preparada sin navegador. La exportación omite secretos; al importar, los secretos vacíos o ausentes preservan las claves ya guardadas en NVS.

### 2. Registro Centralizado de Configuración (`ConfigRegistry`)

Cada dominio activo registra una sección minimalista con su identificador, título, serialización JSON enmascarable y aplicación validada de cambios, compilada condicionalmente según las apps activas del build:

*   **`device` y `wifi` (Globales):** identidad (`robot_name` hasta 24 bytes UTF-8), aspecto (`avatar_style`, `status_bar_mode`), audio/brillo, zona horaria (con sincronización desde navegador), lista de redes Wi-Fi acotada a 5 entradas máximas con descarte de la más antigua inactiva y estado de modo sin conexión persistente.
*   **`voice` (Consolida `VOICE` y `GEMINI`):** API key (`write-only`), modelo y voz, tono (`pitch`), preset de personalidad, prompt personalizado acotado en NVS (con opción extendida en microSD solo si hay tarjeta FAT32; rechazo explícito con aviso si supera el límite sin tarjeta), frase de activación, sensibilidad, tiempos de escucha y gestos/búsqueda. Una migración única e idempotente traslada credenciales y voz previas hacia este bloque al iniciar.
*   **`tv`, `music`, `app_center` y `apps`:** televisores guardados y lista compacta de accesos aprendidos en `TV`; hasta 8 emisoras de radio empaquetadas en NVS junto con preferencias de reproducción para operar `MUSIC` sin tarjeta (dejando listas mayores en microSD opcional); origen de `APP.CENTER` y visibilidad en launcher manteniendo visible `GEMINI` por defecto mientras `VOICE` absorbe `MCP`.

### 3. Pila Wi-Fi Unificada, Provisionamiento Autónomo y `WebSetupService`

*   **Delegación en `WifiManager` y parche de origen:** se retira el aprovisionamiento BLE de *StackChan World* y el cliente Wi-Fi paralelo. Todo el ciclo radio, estado de estación/AP, escaneo, servidor DNS cautivo y reintentos *Comeback Time* se delegan en `WifiManager` y `WifiConfigurationAp`, manteniendo inicialización perezosa desde HAL y actualizando la capa de integración de `XiaoZhi` para leer el nombre del robot desde HAL en lugar de usar un prefijo fijo.
*   **Arranque autónomo con `"Use Offline"`:** si no existen redes guardadas (salvo que el usuario haya activado `"Use Offline"`) o falla la conexión inicial, Mooncake abre el flujo único de aprovisionamiento presentando un único QR de conexión al SoftAP abierto y el botón `"Use Offline"`.
*   **Portal único bajo demanda (`WebSetupService`) y control de sesión por modo:**
    *   En **SoftAP**, la presencia física de la pantalla de aprovisionamiento habilita el portal cautivo abierto durante la sesión activa y mantiene viva la red temporal mientras verifica credenciales nuevas hasta confirmar el botón `"Save & Finish"`.
    *   En **LAN doméstica**, el acceso mutante exige un token efímero incluido en el QR de pantalla o autorización física en 1 toque (`"Authorize Browser"`) si el usuario tecleó la IP manualmente.
    *   Al cerrar la vista o expirar la inactividad, el servidor HTTP y el DNS cautivo se detienen por completo. Toda escritura NVS u operación sobre SD originada en web pasa a una cola ejecutada en una tarea dedicada con pila en SRAM interna, evitando pánicos de caché SPI durante escrituras en flash.

### 4. Consolidación de `VOICE`, UI unificada en `SETUP` y Navegación por Nombre

*   `AppVoice` inyecta dinámicamente `robot_name` y el prompt/preset activo en su configuración de sesión e incorpora los ajustes de tono, micrófono, movimiento al hablar y búsqueda heredados de `AppGemini`.
*   `SETUP` sitúa en cabecera `"Web Setup (QR)"` y `"Wi-Fi"` (selector rápido de redes guardadas y acceso a `"Setup Hotspot"`), manteniendo `"Import from microSD"` accesible bajo `"Advanced"` junto a `AI.Agent`, cuenta M5Stack y restablecimiento de fábrica. La vista unificada de configuración web reacciona al estado de conexión (SoftAP, LAN, cambio de red en vivo o retorno automático a SoftAP si falla un cambio) sin provocar reinicios innecesarios al salir.
*   Toda transición programada entre apps usa búsqueda por nombre registrado en Mooncake en lugar de índices fijos, volviendo de forma segura a la primera página del launcher si la app destino no está compilada en un build modular.

## Alternatives Considered

### Alternative A: Exigir microSD FAT32 obligatoria para configuración de apps y personalidad

*   **Pros**: Libera la partición `nvs` de 16 KB de prompts largos, emisoras y configuraciones por app; permite editar archivos `.txt` directamente desde un PC.
*   **Cons**: Bloquea a usuarios sin tarjeta microSD o con tarjetas modernas (>32 GB) formateadas de fábrica en exFAT; aumenta el riesgo de corrupción FAT32 ante cortes de energía durante escrituras.
*   **Reason for Rejection**: Impide la operación inmediata sin accesorios adicionales; se adoptó el modelo híbrido donde el núcleo funciona en NVS y la microSD queda como capa opcional.

### Alternative B: Guardar toda la configuración sin límites ni empaquetado en NVS

*   **Pros**: Cero dependencia de hardware externo; sin código adicional de empaquetado JSON ni gestión opcional de tarjeta.
*   **Cons**: La partición `nvs` mide 16 KB (`378` entradas compartidas con Wi-Fi, PHY y sistema); almacenar prompts extensos, listas largas o decenas de claves escalares agota el espacio y dispara abortos fatales en `settings.cc`.
*   **Reason for Rejection**: Riesgo directo de bucles de reinicio al superar 378 entradas; se optó por bloques compactos JSON en NVS con topes explícitos y desborde opcional a microSD.

### Alternative C: Ampliar `nvs` o añadir partición LittleFS en `partitions.csv`

*   **Pros**: Permite almacenar varios cientos de KB de configuración interna sin microSD.
*   **Cons**: Cambiar offsets o tamaños en `partitions.csv` rompe actualizaciones OTA en dispositivos ya instalados vía `APP.CENTER`, que solo reescriben particiones de aplicación.
*   **Reason for Rejection**: Incompatibilidad OTA con despliegues existentes de *Community Suite*; se conserva `partitions.csv` intacto dentro de los 16 KB actuales.

### Alternative D: Teclado táctil completo (`lv_keyboard`) en pantalla `320×240` para textos largos

*   **Pros**: Permite ingresar Wi-Fi, API keys y prompts sin necesidad de usar celular ni PC.
*   **Cons**: En 2 pulgadas (`320×240`), un teclado completo deja ~28 px por tecla, elevando la tasa de error al ingresar claves WPA2 o API keys de ~39 caracteres.
*   **Reason for Rejection**: Baja usabilidad táctil para texto complejo; la pantalla local se reserva para controles rápidos y lanzamiento de `Web Setup` vía QR.

### Alternative E: Portal web corriendo 24/7, HTML escrito a mano por app y sin control de sesión

*   **Pros**: La URL local respondería en cualquier momento sin abrir `SETUP`.
*   **Cons**: Un servidor continuo consume sockets TCP y SRAM interna durante `VOICE`, colisiona en `:80` con `GEMINI`, `MUSIC`, `SPEAKER` y `MCP`, duplica recursos web en flash y deja mutaciones expuestas en la red doméstica.
*   **Reason for Rejection**: Compite por recursos críticos del ESP32-S3 y abre superficie sin autorización; se eligió servidor bajo demanda, SPA comprimida única, secretos `write-only` y token de sesión en LAN.

### Alternative F: Lectura automática de `/sd/config/*.txt` al arrancar como semilla o sobreescritura

*   **Pros**: Conserva carga automática sin pasos UI para tarjetas ya preparadas con versiones previas.
*   **Cons**: Crea dos fuentes de verdad en conflicto: una tarjeta antigua pisaría en silencio cambios guardados desde el portal web e introduciría accesos SPI3 al abrir apps.
*   **Reason for Rejection**: Genera estado inconsistente; NVS queda como fuente única del núcleo con importación manual explícita desde microSD en `Web Setup` y `SETUP -> Advanced`.

### Alternative G: Borrado destructivo inmediato vs. migración idempotente de un solo sentido en NVS

*   **Pros (borrado directo / rollback complejo)**: El borrado previo libera entradas al instante; una máquina de rollback bidireccional revertiría errores parciales entre namespaces antiguos y nuevos.
*   **Cons**: Borrar los namespaces heredados antes de confirmar la escritura en `"app_voice"` pierde la API key ante un fallo de espacio o corte de energía; mantener reversión bidireccional añade código y entradas NVS extra sin utilidad tras el primer arranque.
*   **Reason for Rejection**: Se eligió migración idempotente de un solo sentido: copiar claves válidas omitiendo valores corruptos, confirmar escritura en el destino y solo después eliminar los namespaces duplicados.

--------------------------------------------------------------------------------

## Non-Functional Requirements

*   **Security & Privacy**:
    *   Las lecturas del portal web y las exportaciones de respaldo nunca devuelven claves API ni contraseñas Wi-Fi en texto plano (solo indicadores de estado establecido o vista enmascarada).
    *   En modo LAN, toda mutación (`POST`) exige un token de sesión efímero vinculado al QR de pantalla o autorizado en 1 toque físico en el robot; el portal no habilita CORS abierto.
    *   En modo SoftAP, el punto de acceso abierto opera únicamente mientras la pantalla activa de aprovisionamiento está abierta (con apagado automático por tiempo límite o al pulsar `"Use Offline"` / `"Save & Finish"`).
*   **Performance, Memory & Storage Budget**:
    *   Toda lectura/escritura NVS y acceso SPI3 a microSD disparado desde la capa web se serializa en una tarea dedicada cuya pila reside en SRAM interna, evitando pánicos de caché SPI bajo PSRAM al escribir en flash y protegiendo al servidor HTTP frente al watchdog.
    *   Presupuesto máximo en partición `nvs` (`16 KB` = `378` entradas): el estado base completo de *Community Suite* debe mantenerse en **≤ 210 entradas**, reservando ≥ 168 entradas libres para compactación interna de páginas NVS.
    *   La SPA web comprimida con gzip no debe superar **18 KB** en flash para mantener margen holgado de OTA en `ota_0`.
*   **Rollout, Compatibility & Reliability**:
    *   Migración única e idempotente de configuraciones previas de Gemini hacia el bloque unificado de voz sin pérdida de API key ni preferencia de voz cuando el origen sea íntegro.
    *   Toda etiqueta UI en LVGL y en el portal web sigue la convención en **inglés** definida en [stackchan-app-dev](../../.agents/skills/stackchan-app-dev/SKILL.md), respetando las cotas de barra superior en ambos modos de visibilidad.
    *   Compatibilidad estricta con compilaciones modulares por flag de app y builds individuales de una sola aplicación.

### Additional Resources

*   RFC previo: [`autonomous_web_config.md`](./autonomous_web_config.md)
*   Guía de arquitectura y UI LVGL: [`stackchan-app-dev`](../../.agents/skills/stackchan-app-dev/SKILL.md)

--------------------------------------------------------------------------------

## Detailed Implementation Plan

### Contratos Técnicos Transversales

#### Contrato de Claves NVS y Presupuesto de Entradas (`16 KB` = `378` entradas totales)

| Namespace | Clave(s) | Tipo NVS | Contenido / Tope | Peor caso (entradas) |
| --- | --- | --- | --- | --- |
| `"device"` | `"cfg_v1"` | `str` (JSON compacto) | `name` (<= 24 B UTF-8), `av`, `sb`, `br`, `vol` (~85 B) | `1` ns + `4` = **5** |
| `"system"` | `"tz"`, audio/panel legado | `str` / `u8` | Zona horaria POSIX (<= 48 B) + compatibilidad HAL | `1` ns + `5` = **6** |
| `"app_config"` | `"is_configed"`, `"offline_mode"` | `u8` / `u8` | Flags de primer onboarding y modo sin conexión | `1` ns + `2` = **3** |
| `"warm_boot"` | `"app_name"`, `"setup_mode"`, `"app_index"` | `str` / `u8` / `i32` | `app_name` (<= 24 B), `setup_mode` (`0=None,1=Provisioning,2=XiaozhiBind`) | `1` ns + `4` = **5** |
| `"feature_toggles"` | `"visible_mask_v4"` | `u32` | Máscara de visibilidad en launcher (`hal_toggles.h`) | `1` ns + `1` = **2** |
| `"wifi"` | `"ssid"`, `"ssid1..4"`, `"password"`, `"password1..4"` | `str` | Gestionado por `SsidManager` acotado a **MAX 5 SSIDs** | `1` ns + `35` = **36** |
| `"app_voice"` | `"api_key"`, `"cfg_v1"` | `str`, `str` (JSON) | `api_key` (~64 B aislada) + JSON (`model`, `voice`, `pitch`, `preset`, `prompt` <= 400 B UTF-8, flags ~620 B) | `1` ns + `4` + `21` = **26** |
| `"app_tv"` | `"tv_list"`, `"active_idx"`, `"learned_apps"` | `str`, `i32`, `str` | TVs (~250 B), índice activo, `kMaxLearned = 12` (~360 B) | `1` ns + `23` = **24** |
| `"music_player"` | `"cfg_v1"` | `str` (JSON) | Hasta **8** emisoras `Nombre\|URL` + `loop`, `shuffle`, `lights`, `move` (~640 B) | `1` ns + `21` = **22** |
| `"app_center"` | `"cfg_v1"` | `str` (JSON) | `source` (`Official\|Community\|SD`) + `custom_url` (<= 192 B) | `1` ns + `7` = **8** |
| `"alarm_clock"` | alarmas activas | `str` / `u8` | Estado y horarios compactos | **8** |
| ESP-IDF / sistema | `"phy"`, `"nvs.net80211"`, calibración | sistema | Datos RF Wi-Fi y tabla PHY internos | **~60** |
| **Total estado base** | — | — | **Presupuesto máximo objetivo: ≤ 210 / 378** (**≥ 168 libres**) | **~205 / 378** |

*   **Regla de limpieza tras migrar:** `"app_gemini"` y `"gemini_live"` se borran tras confirmar `ESP_OK` al escribir `"app_voice"`, recuperando sus entradas dentro de este presupuesto.
*   **Regla de rebase de prompt (> 400 UTF-8 bytes):** si `system_prompt` excede `400` bytes UTF-8:
    *   Sin microSD FAT32 montada: el servidor devuelve HTTP `400` (`{"error":"prompt_too_long","max_bytes":400}`) y la SPA muestra aviso sin borrar el texto escrito por el usuario.
    *   Con microSD FAT32 montada: el usuario puede guardar la versión extendida (hasta 4 KB) en `/sd/config/personality_ext.txt` activando `"ext_prompt":true` en `"app_voice"/"cfg_v1"`, conservando en NVS los primeros 400 bytes válidos como respaldo si luego se retira la tarjeta.

#### Contrato de Formato Canónico Backup / Import y Política de Secretos

```json
{
  "version": 1,
  "sections": {
    "device": { "robot_name": "StackChan", "avatar_style": 2, "status_bar_mode": 0, "brightness": 80, "volume": 70, "timezone": "UTC0" },
    "voice": { "api_key_set": true, "model": "gemini-3.8-live", "voice": "Charon", "pitch_pct": 100, "personality_preset": 0, "system_prompt": "", "ext_prompt": false, "wake_phrase": "Hey StackChan", "wake_sens": 60, "listen_timeout_s": 8, "mic_sens": 75, "speak_move": true, "dance": false, "google_search": true },
    "tv": { "active_idx": 0, "tv_list": [], "learned_apps": [] },
    "music": { "stations": [], "loop_mode": 0, "shuffle": false, "lights": true, "move": true },
    "app_center": { "source": "Official", "custom_url": "" },
    "apps": { "visible_mask": 1023 }
  }
}
```

*   `readJson(out, maskSecrets=true)` omite `api_key` y contraseñas Wi-Fi en `GET /api/config`, `GET /api/config/export` y `/sd/config/backup.json`, exponiendo únicamente `"api_key_set": bool` o el listado de SSIDs sin password.
*   `applyJson(in, outErr)` preserva el secreto existente en NVS cuando `api_key` o `password` vienen ausentes o vacíos (`""`); solo sobrescribe ante cadena no vacía o borra explícitamente cuando llega `"clear_api_key": true`.

---

### Target Files to Create/Modify

#### 1. `firmware/main/hal/config/safe_nvs.h`, `firmware/main/hal/config/safe_nvs.cpp` (Create)

*   **Type / Scope**: HAL NVS Wrapper & Internal-SRAM Worker.
*   **Proposed Changes**: Reemplaza el patrón abortivo `ESP_ERROR_CHECK(...)` de `Settings` (`firmware/xiaozhi-esp32/main/settings.cc`) por una clase `SafeNvs` con retornos `esp_err_t` / `bool` verificables en `open`, `getString`, `setString`, `getInt`, `setInt`, `getBool`, `setBool`, `eraseKey`, `eraseNamespace` y `commit`. Añade `writeStringSparse(ns, key, val, defaultVal)` (elimina la clave si `val == defaultVal` o vacío) y `getUsageStats(usedEntries, totalEntries)` sobre `nvs_get_stats(nullptr, &stats)`. Ante `ESP_ERR_NVS_NOT_ENOUGH_SPACE`, aborta la escritura de forma limpia preservando la clave anterior y reportando error legible. Provee además un ejecutor serializado en tarea dedicada (`xTaskCreateWithCaps(..., 6144, ..., 4, ..., MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)`) para que cualquier operación de flash/NVS o SD disparada por la pila web bajo `CONFIG_SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY=y` nunca corra sobre stack en PSRAM.

#### 2. `firmware/main/hal/config/config_registry.h`, `firmware/main/hal/config/config_registry.cpp` (Create)

*   **Type / Scope**: Central Configuration Schema & One-Time Migration.
*   **Proposed Changes**: Define la interfaz minimalista `IConfigSection` de cuatro miembros: `const char* id() const`, `const char* title() const`, `void readJson(cJSON* out, bool maskSecrets) const` y `bool applyJson(const cJSON* in, std::string& outErr)`. Implementa `ConfigRegistry` para emitir/aplicar el JSON canónico unificado (reutilizado idénticamente por web, descarga/carga de respaldo y microSD) y registrar bajo `#if STACKCHAN_ENABLE_APP_*` las secciones:
    *   `device` (siempre): `"device"/"cfg_v1"` (`robot_name` max 24 B UTF-8, `avatar_style`, `status_bar_mode`, `brightness`, `volume`) + `"system"/"tz"`.
    *   `wifi` (siempre): lee la lista en `SsidManager`, expone estado de conexión/modo offline y encapsula alta/reemplazo/borrado en `"wifi"` mediante `SafeNvs` con tope estricto **MAX 5 redes** y verificación previa de espacio NVS antes de sincronizar con `SsidManager` (evitando el patrón `ESP_ERROR_CHECK` de su ruta heredada `SaveToNvs()`).
    *   `voice` (`#if STACKCHAN_ENABLE_APP_VOICE || STACKCHAN_ENABLE_APP_GEMINI`): lee/escribe `"app_voice"/"api_key"` y `"app_voice"/"cfg_v1"`, eliminando el campo especulativo `provider`. Implementa `migrateLegacyGeminiToVoice()` de forma idempotente al arrancar: lee claves de `"app_gemini"` y `"gemini_live"` ignorando entradas ausentes o cadenas corruptas/truncadas (conservando defaults en ese campo), hace `commit` primero en `"app_voice"` y solo tras `ESP_OK` borra los namespaces duplicados antiguos.
    *   `tv` (`#if STACKCHAN_ENABLE_APP_TV || STACKCHAN_ENABLE_APP_VOICE`): mutadores seguros sobre `"app_tv"` (`tv_list`, `active_idx`, `learned_apps`).
    *   `music` (`#if STACKCHAN_ENABLE_APP_MUSIC || STACKCHAN_ENABLE_APP_VOICE`): mutadores sobre `"music_player"/"cfg_v1"` (hasta 8 emisoras + flags).
    *   `app_center` y `apps` (siempre): `"app_center"/"cfg_v1"` y lectura/escritura sobre `hal_toggles` (`"feature_toggles"/"visible_mask_v4"`).

#### 3. `firmware/main/hal/storage/sd_storage_service.h`, `firmware/main/hal/storage/sd_storage_service.cpp` (Create)

*   **Type / Scope**: Shared HAL FAT32 microSD Service.
*   **Proposed Changes**: Ubicado bajo `hal/storage/` para preservar dependencias unidireccionales (`apps -> hal` y `assets -> hal`, evitando que HAL o `assets.cpp` dependan de `apps/`). Consolida el montaje `SPI3_HOST` / `GPIO_NUM_4` bajo un único `std::mutex` global con adquisición acotada (`trylock`/timeout `<= 2000 ms` desde handlers web para no bloquear watchdog ni `httpd`). Expone `MountResult { Ok, NoCard, NotFat32, Busy, IoError }`, lectura/escritura atómica en `/sd/config/`, `exportBackupJson(ConfigRegistry&)` hacia `/sd/config/backup.json` y `importFromSd(ConfigRegistry&)` (priorizando `/sd/config/backup.json` o parseando manualmente `/sd/config/*.txt` legados vía el mismo `ConfigRegistry::applyJson`). Todas las llamadas disparadas desde HTTP corren en el worker de SRAM interna.

#### 4. `firmware/main/hal/web_setup/web_setup_service.h`, `firmware/main/hal/web_setup/web_setup_service.cpp` (Create)

*   **Type / Scope**: On-Demand HTTP `:80` Service over `WifiManager` / `WifiConfigurationAp`.
*   **Proposed Changes**: Actúa como controlador único de sesión web sin reimplementar driver APSTA ni DNS fuera de `78__esp-wifi-connect`:
    *   *Integración con `WifiManager` / `WifiConfigurationAp`:* delega el encendido de `WIFI_MODE_APSTA` (`WIFI_AUTH_OPEN`, SSID `<robot_name>-XXXX` saneado), `DnsServer` (`:53`), redirecciones cautivas (`/generate_204`, `/hotspot-detect.html`, `/connecttest.txt`), escaneo y verificación *Comeback Time* (2 intentos / 3000 ms) en `WifiManager` / `WifiConfigurationAp` mediante hook de rutas HTTP sobre su instancia activa en SoftAP; en modo LAN STA levanta su servidor `httpd` en `:80` únicamente mientras dura la pantalla `SETUP -> Web Setup`. Se detiene por completo (`httpd_stop()` + `WifiManager::StopConfigAp()`) al salir o tras `10 minutos` de inactividad, garantizando exclusión mutua en `:80` con `AppGemini`, `AppMcp`, `MusicWifiService` y `SpeakerWifiService`.
    *   *Autorización diferenciada (SoftAP vs. LAN STA):* en modo **SoftAP**, la redirección cautiva va directo a `http://192.168.4.1/` sin segundo QR ni token en URL mientras la pantalla física de aprovisionamiento esté activa. En modo **LAN STA**, exige cabecera `X-Setup-Token` contra el token aleatorio de 6 caracteres embebido en el QR (`http://<lan-ip>/?t=<token>`), o bien entrega dicho token una sola vez mediante `GET /api/auth/poll?nonce=<hex>` tras pulsar `"Authorize Browser"` en la pantalla táctil del robot. Nunca emite `Access-Control-Allow-Origin: *`.
    *   *Secuencia `"Save & Finish"` en SPA (SoftAP):* al pulsar `"Save & Finish"`, la SPA envía primero `POST /api/config`, espera `200`, luego envía `POST /api/wifi/test` si hay credenciales nuevas (manteniendo APSTA y portal cautivo activos hasta obtener IP/éxito) y finaliza con `POST /api/wifi/finish`, que limpia `"offline_mode"`, responde `200`, drena `300 ms` el socket y cierra el SoftAP/portal pasando al launcher.
    *   *Contratos REST JSON explícitos:*

| Ruta | Auth | Request JSON | Response `200 OK` | Códigos de Error |
| --- | --- | --- | --- | --- |
| `GET /` | Abierta en sesión (SoftAP / LAN) | — | `setup_portal.html.gz` (`Content-Encoding: gzip`) | `404` |
| `GET /api/config` | Abierta en sesión (SoftAP / LAN) | — | `{"mode":"softap\|lan","authorized":bool,"sd":{"mounted":bool,"fat32":bool},"nvs":{"used":int,"total":378},"sections":{...}}` | `500` |
| `GET /api/auth/poll` | LAN (`?nonce=`) | Query `nonce` hex | `{"authorized":bool,"token":"..."}` | `400` |
| `POST /api/config` | Token `X-Setup-Token` en LAN / abierta en SoftAP | `{"sections":{"<id>":{...}}}` | `{"ok":true,"nvs":{"used":int,"total":378}}` | `400` (`invalid_json`, `prompt_too_long`, `field_limit`), `403`, `507` (`nvs_full`) |
| `GET /api/wifi/scan` | Abierta en sesión (SoftAP / LAN) | — | `{"aps":[{"ssid":str,"rssi":int,"auth":str}]}` | `503` |
| `POST /api/wifi/test` | Token `X-Setup-Token` en LAN / abierta en SoftAP | `{"ssid":str,"password":str}` | `{"ok":true,"ip":str}` | `400`, `403`, `409` (`wifi_auth_failed`) |
| `POST /api/wifi/switch` | Token `X-Setup-Token` en LAN | `{"ssid":str,"password":str}` | `{"status":"switching"}` (drena `300 ms`, prueba ~18 s manteniendo red previa o cae a SoftAP) | `400`, `403`, `409` |
| `POST /api/wifi/finish` | Abierta en SoftAP | `{}` | `{"ok":true}` (valida al menos 1 SSID guardado, limpia `offline_mode` y cierra SoftAP tras `300 ms`) | `409` (`no_saved_wifi`) |
| `GET /api/config/export` | Abierta en sesión (SoftAP / LAN) | — | JSON canónico (`Content-Disposition: attachment`) | `500` |
| `POST /api/config/import` | Token `X-Setup-Token` en LAN / abierta en SoftAP | JSON canónico (`version: 1`) | `{"ok":true,"applied":[str]}` | `400`, `403`, `507` |
| `POST /api/sd/export` | Token `X-Setup-Token` en LAN / abierta en SoftAP | `{}` | `{"ok":true,"path":"/sd/config/backup.json"}` | `403`, `409` (`no_sd_card`, `not_fat32`), `503` (`sd_busy`) |
| `POST /api/sd/import` | Token `X-Setup-Token` en LAN / abierta en SoftAP | `{}` | `{"ok":true,"source":"backup_json\|legacy_txt"}` | `403`, `409` (`no_sd_card`, `not_fat32`, `not_found`), `507` |
| `POST /api/reboot` | Token `X-Setup-Token` en LAN / abierta en SoftAP | `{}` | `{"ok":true}` (`esp_restart()` tras `300 ms`) | `403` |

#### 5. `firmware/main/hal/web_setup/setup_portal.html` (Create -> genera `setup_portal.html.gz` en build)

*   **Type / Scope**: Embedded Single-Page Web UI (English, ≤ 18 KB comprimido).
*   **Proposed Changes**: SPA única HTML/CSS/JS sin dependencias externas (los descriptores estáticos de formularios residen directamente en este archivo, evitando generación de esquema en C++). Consulta `GET /api/config`, renderiza pestañas para las secciones activas en la respuesta, muestra medidor NVS (`used / 378 entries`), contador de bytes UTF-8 para `robot_name` (`<= 24`) y `system_prompt` (`<= 400` NVS, o extensión microSD solo si `sd.fat32 == true`), campo `"Leave blank to keep current"` para `api_key`, botón `"Use Browser Timezone"`, escáner Wi-Fi, secuencia `"Save & Finish"` en SoftAP y botones `"Download Backup"`, `"Restore Backup"`, `"Import from microSD"` y `"Export to microSD"`. En modo LAN sin `?t=`, sondea `/api/auth/poll?nonce=...` mostrando aviso para pulsar `"Authorize Browser"` en pantalla.

#### 6. `firmware/main/apps/app_setup/workers/web_setup_worker.cpp` (Create)

*   **Type / Scope**: Unified Reactive Setup LVGL Worker UI (English).
*   **Proposed Changes**: Unifica en una sola clase `WebSetupWorker` todos los estados publicados por `WebSetupService` (`SoftApProvisioning`, `LanPortal`, `SwitchingWifi`, `FallbackSoftAp`), evitando puntos muertos cuando falla un cambio Wi-Fi en LAN (CUJ 3). Usa estrictamente las cotas del panel `320×240` bajo `view::get_status_bar_top_offset()` (`top_y`): QR `132×132` centrado en `y = top_y + 6`, etiqueta de SSID/IP/estado en `y = top_y + 144` (altura `28 px`), y barra inferior de botones en `y = 182`, altura `42 px` (`"Use Offline"` en SoftAP; `"Authorize Browser"` y `"Close"` en LAN). En SoftAP muestra únicamente el QR Wi-Fi (`WIFI:T:nopass;S:<RobotName>-XXXX;;`) y estado en vivo sin segundo QR; al salir no marca reinicio global pendiente.

#### 7. `firmware/tests/config_registry_test.cpp`, `firmware/tests/CMakeLists.txt` (Create / Modify)

*   **Type / Scope**: Host-Side Unit Tests (C++23, sin hardware ESP-IDF).
*   **Proposed Changes**: Como `firmware/tests/CMakeLists.txt` actualmente solo compila código C++ puro en host sin runtime NVS/VFS de ESP-IDF, añade un stub en memoria de `SafeNvs` (emulando conteo de entradas por namespace/longitud UTF-8 y `ESP_ERR_NVS_NOT_ENOUGH_SPACE`) y pruebas con `cJSON` para validar topes (`robot_name` 24 bytes UTF-8, `system_prompt` 400 bytes UTF-8, 5 SSIDs, 8 emisoras), enmascarado y preservación de secretos en import/export, borrado *sparse*, migración segura con campos corruptos y parseo de importación manual `/sd/config/*.txt`.

#### 8. `firmware/main/hal/hal.h`, `firmware/main/hal/hal.cpp` (Modify)

*   **Type / Scope**: HAL Public Interface, Lazy Wi-Fi Init & Unified Warm-Boot.
*   **Proposed Changes**: Añade `getRobotName()`, `setRobotName(std::string_view)`, `isOfflineMode()`, `setOfflineMode(bool)`, `ensureWifiInitialized()` (inicialización perezosa de `WifiManager` solo cuando la red es necesaria, nunca durante `"Use Offline"`), y reemplaza `requestWifiProvisioning` / `requestAppSetup` duplicados por un único `enum class SetupMode { None = 0, Provisioning = 1, XiaozhiBind = 2 }` con `setPendingSetupMode(SetupMode)` (traspaso en memoria dentro del mismo arranque sin reiniciar), `consumeSetupMode()` y `"warm_boot"/"setup_mode"` integrado en `requestWarmRebootByName(std::string_view appName, SetupMode mode = SetupMode::None)` + `getWarmRebootTargetName()`. Limpia `requestWarmReboot(0)` en `_stackchan_update_task` usando `"LAUNCHER"`.

#### 9. `firmware/main/hal/hal_network.cpp`, `firmware/main/hal/hal_app_setup.cpp`, `firmware/main/hal/board/stackchan.cc`, `firmware/patches/xiaozhi-esp32.patch` (Modify)

*   **Type / Scope**: Autonomous Network Boot & `WifiBoard` Prefix Patch.
*   **Proposed Changes**: `Hal::startNetwork()` verifica `isOfflineMode()`: si es `true` y `SsidManager` está vacío, omite encender Wi-Fi y devuelve estado offline al launcher; de lo contrario inicializa `WifiManager` de forma perezosa y, si falla la asociación sin redes válidas, llama `setPendingSetupMode(SetupMode::Provisioning)` para abrir el SoftAP directamente al montar `AppLauncher` en el mismo arranque (sin `esp_restart()` ni el mensaje heredado de *StackChan World*). Desde `XiaoZhi`, `M5StackCoreS3Board::StartWifiConfigMode()` invoca `requestWarmRebootByName("SETUP", SetupMode::Provisioning)` para regresar a Mooncake en aprovisionamiento, mientras `SetupMode::XiaozhiBind` queda aislado solo para `AI.AGENT` si solicita vinculación explícita de XiaoZhi. Se añade un parche de ~5 líneas en `firmware/patches/xiaozhi-esp32.patch` sobre `firmware/xiaozhi-esp32/main/boards/common/wifi_board.cc` para que `WifiBoard::StartNetwork()` consulte `robot_name` saneado desde HAL en lugar de fijar `"Xiaozhi"`.

#### 10. `firmware/main/hal/hal_ble.cpp` (Modify)

*   **Type / Scope**: Retiro de aprovisionamiento Wi-Fi por BLE.
*   **Proposed Changes**: Desacopla `isAppConfiged()` / `markAppConfigured()` del flujo BLE de *StackChan World* (usando `"app_config"/"is_configed"` marcado por `WebSetupService`, `"Use Offline"` o `startup.cpp`), y retira `StackChanWifiStation` y `WifiConfigServer` de la ruta de configuración Wi-Fi principal para dejar a `WifiManager` como dueño único del estado de red.

#### 11. `firmware/main/hal/hal_app_center.cpp` (Modify)

*   **Type / Scope**: Store Storage Cleanup.
*   **Proposed Changes**: Sustituye `ensure_sd_mounted()` por `SdStorageService` (`hal/storage/`), usa `SafeNvs` en `"app_center"/"cfg_v1"` y elimina la lectura automática silenciosa de `/sd/config/store.txt` en `getCustomAppStoreUrl()`.

#### 12. `firmware/main/hal/hal_toggles.h`, `firmware/main/hal/hal_toggles.cpp` (Modify)

*   **Type / Scope**: Launcher Visibility Registry.
*   **Proposed Changes**: Conserva `GEMINI` visible por defecto mientras `VOICE` completa la absorción de `MCP` y expone lectura/escritura hacia la sección `apps` de `ConfigRegistry`.

#### 13. `firmware/main/apps/app_launcher/app_launcher.cpp` (Modify)

*   **Type / Scope**: Boot Onboarding & Named Warm-Reboot Lookup.
*   **Proposed Changes**: En `onLauncherOpen()`, abre `WebSetupWorker` (modo `SoftApProvisioning`) cuando `consumeSetupMode() == SetupMode::Provisioning`, o en primer arranque si `!isAppConfiged() && !isOfflineMode() && SsidManager::GetSsidList().empty()`. En `create_launcher_view()`, resuelve `getWarmRebootTargetName()` por coincidencia con `props.name` (invariante garantizado porque `main.cpp` registra todas las apps compiladas en Mooncake antes de abrir el launcher); si la app nombrada no está presente en un build standalone (`-App ...`), hace fallback seguro a la página `0` del launcher sin crashear.

#### 14. `firmware/main/apps/app_setup/app_setup.cpp`, `workers/workers.h`, `workers/connectivity.cpp`, `workers/startup.cpp`, `workers/account.cpp` (Modify)

*   **Type / Scope**: Reorganización de `SETUP` y modo offline.
*   **Proposed Changes**:
    *   `app_setup.cpp`: sitúa `"Web Setup (QR)"` y `"Wi-Fi"` (estado, selector rápido entre redes guardadas en `SsidManager` y botón `"Setup Hotspot"`) al inicio del menú, seguidos de `"Device"`, `"Voice"`, `"Hardware Test"`, `"Apps & Updates"` y `"Advanced"` (donde se añade `"Import from microSD"` offline junto a `AI.Agent`, `M5Stack Account` y `Factory Reset`). Usa `requestWarmRebootByName("SETUP")` y **no** activa `_need_warm_reset = true` al salir de `WebSetupWorker`.
    *   `connectivity.cpp` y `startup.cpp`: reemplazan el flujo de *StackChan World* por el selector rápido y la vista unificada `WebSetupWorker`.
    *   `account.cpp`: al moverse bajo `"Advanced"`, omite esperas bloqueantes de 5 segundos en red cuando no existe vinculación M5Stack previa.

#### 15. `firmware/main/apps/app_voice/app_voice.h`, `firmware/main/apps/app_voice/app_voice.cpp` (Modify)

*   **Type / Scope**: Asistente `VOICE` unificado y personalizado.
*   **Proposed Changes**: Consume `ConfigRegistry` (`"voice"` + `robot_name`), portando `pitch_pct` (resampling en `spk_task_loop`), `mic_sens`, `speak_move` y `google_search` desde `AppGemini`. `send_setup_message()` arma el encabezado del `systemInstruction` con `robot_name`, preset elegido y `system_prompt` (o `/sd/config/personality_ext.txt` vía `SdStorageService` si `ext_prompt == true` y FAT32 está montado, usando el fallback de NVS si falta la SD). Retira la carga automática de `gemini.txt` y `voice.txt` en `onOpen()`, actualiza la pantalla `NeedKey` hacia `"Configure in SETUP > Web Setup"` y migra a `requestWarmRebootByName("VOICE")`.

#### 16. `firmware/main/apps/app_gemini/app_gemini.cpp` (Modify)

*   **Type / Scope**: Consolidación compartida con `VOICE`.
*   **Proposed Changes**: Lee y guarda desde la sección compartida `"voice"` de `ConfigRegistry` en lugar de `"gemini_live"` y sobreescrituras automáticas por `/sd/gemini.txt`. Usa `SdStorageService` (`hal/storage/`) para acceso residual a tarjeta y `requestWarmRebootByName("GEMINI")`.

#### 17. `firmware/main/apps/common/tv_remote_service.h`, `firmware/main/apps/common/tv_remote_service.cpp` (Modify)

*   **Type / Scope**: TV NVS Budget & Config Integration.
*   **Proposed Changes**: Reduce `kMaxLearned` de `24` a `12`, sustituye escrituras `Settings` por `SafeNvs` en `"app_tv"`, elimina la carga automática de `/sd/config/tv.txt` y `/sd/config/tv_apps.txt` en `loadConfig()` y expone mutadores hacia la sección `tv` de `ConfigRegistry`.

#### 18. `firmware/main/apps/common/music_engine.cpp`, `firmware/main/apps/app_music_player/music_wifi_service.cpp`, `firmware/main/apps/app_music_player/app_music_player.cpp` (Modify)

*   **Type / Scope**: Music SD Mutex & Radio NVS Core.
*   **Proposed Changes**: Reemplazan montaje/lecturas directas de `/sd` por `SdStorageService` (`hal/storage/`), persisten hasta `8` emisoras junto a preferencias de reproducción en `"music_player"/"cfg_v1"` vía `SafeNvs` (usando `/sd/config/radio_ext.txt` solo si existe lista extendida opcional, nunca sobreescribiendo automáticamente por `/sd/config/radio.txt`), y cambian `requestWarmReboot(6)` por `requestWarmRebootByName("MUSIC")`.

#### 19. `firmware/main/apps/common/community_helpers.h`, `firmware/main/assets/assets.cpp`, `firmware/main/apps/app_alarm/alarm_service.cpp`, `firmware/main/apps/app_alarm/app_alarm.cpp` (Modify)

*   **Type / Scope**: Unificación de montaje SD y warm-reboot.
*   **Proposed Changes**: `community_helpers.h` (`mount_sd_temp` / `unmount_sd_temp`) y `assets.cpp` (`scan_sd_avatar_dir_locked`) delegan el montaje en `SdStorageService` (`hal/storage/`); `app_alarm.cpp` usa `SdStorageService` para escaneo de tonos y `requestWarmRebootByName("ALARM")` junto a `alarm_service.cpp`.

#### 20. Callers de índices fijos en apps restantes (Modify)

*   **Type / Scope**: Warm-Reboot por nombre.
*   **Files**: `firmware/main/apps/app_app_center/app_app_center.cpp`, `firmware/main/apps/app_avatar/app_avatar.cpp`, `firmware/main/apps/app_dance/app_dance.cpp`, `firmware/main/apps/app_espnow_ctrl/app_espnow_ctrl.cpp`, `firmware/main/apps/app_ezdata/app_ezdata.cpp`, `firmware/main/apps/app_mcp/app_mcp.cpp`.
*   **Proposed Changes**: Reemplazan `GetHAL().requestWarmReboot(N)` por `GetHAL().requestWarmRebootByName("<APP_NAME>")`.

#### 21. `firmware/main/CMakeLists.txt` y documentación (`README.md`, `firmware/README.md`, `docs/ROADMAP.md`) (Modify)

*   **Type / Scope**: CMake Gzip Build Integration & Docs.
*   **Proposed Changes**:
    *   `firmware/main/CMakeLists.txt` genera `${CMAKE_CURRENT_BINARY_DIR}/setup_portal.html.gz` en tiempo de build mediante `add_custom_command(OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/setup_portal.html.gz COMMAND ${Python3_EXECUTABLE} -c "import gzip,pathlib,sys; pathlib.Path(sys.argv[2]).write_bytes(gzip.compress(pathlib.Path(sys.argv[1]).read_bytes(), compresslevel=9))" "${CMAKE_CURRENT_SOURCE_DIR}/hal/web_setup/setup_portal.html" "${CMAKE_CURRENT_BINARY_DIR}/setup_portal.html.gz" DEPENDS hal/web_setup/setup_portal.html)` (embebido con `EMBED_FILES` exponiendo los símbolos de enlazador `_binary_setup_portal_html_gz_start` y `_binary_setup_portal_html_gz_end`), y compila explícitamente sin globs `hal/config/safe_nvs.cpp`, `hal/config/config_registry.cpp`, `hal/storage/sd_storage_service.cpp` y `hal/web_setup/web_setup_service.cpp` en todas las variantes (`suite`, `labs`, standalone `-App ...`).
    *   Se actualizan `README.md`, `firmware/README.md` y `docs/ROADMAP.md` documentando el arranque autónomo sin *StackChan World*, el modo `"Use Offline"`, el papel opcional de microSD FAT32 e import/export JSON en `Web Setup` y `SETUP -> Advanced`.

---

### Verification Plan

*   **Compilation/Build**:
    *   Compilación completa del pack principal verificando margen libre en `ota_0` (`0x4f0000`): `cd firmware && idf.py build` (o `./scripts/fast_build.ps1 -Pack suite`).
    *   Compilación del pack experimental y builds modulares standalone (`./scripts/fast_build.ps1 -Pack labs` y `./scripts/fast_build.ps1 -App voice`) confirmando que `ConfigRegistry`, `SdStorageService`, `SafeNvs`, `WebSetupService` y `setup_portal.html.gz` enlazan sin símbolos huérfanos bajo cualquier combinación `STACKCHAN_ENABLE_APP_*`.
*   **Unit Tests (Host C++ con stub NVS en memoria)**:
    *   Ejecutar suite completa incluyendo `config_registry_test`:
        `cmake -S firmware/tests -B firmware/build-host-tests && cmake --build firmware/build-host-tests && ctest --test-dir firmware/build-host-tests --output-on-failure`
    *   Verificar límites (`24 UTF-8 bytes`, `400 UTF-8 bytes`, 5 SSIDs, 8 emisoras), enmascarado y preservación de secretos en import/export, borrado *sparse*, migración ante campos corruptos y parseo manual `/sd/config/*.txt`.
*   **Desktop UI Simulator (`LVGL 9.5 + SDL2`)**:
    *   Alcance explícito: el simulador de escritorio (`./firmware/sim/run_sim.ps1`) es visual y no ejecuta pila Wi-Fi/NVS/SD real; si se vinculan datos mock de `WebSetupWorker` al simulador, verificar renderizado de QR (`LV_USE_QRCODE`), botones `"Use Offline"`, `"Authorize Browser"` y `"Close"` y márgenes bajo `view::get_status_bar_top_offset()` en modos `Fixed` y `AutoHide`.
*   **Hardware Integration & CUJ Validation (M5Stack CoreS3)**:
    *   **CUJ 1 (Sin Wi-Fi ni SD + `"Use Offline"`):** tras `idf.py erase-flash` y arranque limpio sin microSD, comprobar apertura directa del portal cautivo en iOS/Android desde el SoftAP abierto sin segundo QR; validar que `Save & Finish` ejecuta `POST /api/config -> POST /api/wifi/test -> POST /api/wifi/finish` sin cortar el AP prematuramente; y comprobar tras `"Use Offline"` que reinicios posteriores inician offline directo al launcher sin reabrir SoftAP.
    *   **CUJ 2 (LAN `Web Setup`, token y `VOICE`):** abrir `SETUP -> Web Setup`, verificar rechazo HTTP `403` sin `X-Setup-Token`, probar acceso vía QR y vía IP manual + `"Authorize Browser"`, verificar que `GET /api/config` y `GET /api/config/export` omiten `api_key` en texto plano, editar `robot_name` + prompt (incluyendo rechazo HTTP `400` con >400 bytes UTF-8 sin SD), comprobar aplicación inmediata sin warm-reboot y cierre completo de `:80` al pulsar `"Close"`.
    *   **CUJ 3 (Cambio Wi-Fi fallido en LAN -> SoftAP reactivo):** enviar SSID inválido desde `Web Setup` en LAN; verificar respuesta `200 {"status":"switching"}`, transición reactiva en pantalla `WebSetupWorker` sin bloqueos y recuperación previa o caída limpia al QR SoftAP tras ~18 s.
    *   **CUJ 4 (MicroSD opcional, concurrencia y presupuesto NVS):** probar sin SD, con tarjeta exFAT (aviso sin crash) y con FAT32 ejecutando `POST /api/sd/export`, `POST /api/sd/import` y `"Import from microSD"` offline bajo `SETUP -> Advanced`; confirmar en `GET /api/config` que la partición `nvs` permanece en **≤ 210 / 378 entradas** sin abortos ni disparos del watchdog.

--------------------------------------------------------------------------------

*Drafted with EGM*
