# Kallampa

Controlador de fructificación para cultivo de hongos basado en ESP32 DevKit (PlatformIO + Arduino).

## Conexiones

| Componente | Pin del componente | Pin del ESP32 | Notas |
|---|---|---|---|
| DHT22 | VCC (+) | GPIO5 | Se alimenta desde un pin (no del 3V3) para que el ESP32 pueda reiniciarlo si deja de leer. |
| DHT22 | DATA (out) | GPIO4 | Si es el sensor suelto (4 patas, sin módulo), poner una resistencia de 10kΩ entre DATA y VCC (+) del sensor. Los módulos de 3 pines ya la traen. |
| DHT22 | GND (−) | GND | |
| SHT30 | VIN / VCC | GPIO5 | Igual que el DHT22: desde un pin para poder reiniciarlo (consume ~1,5 mA). **3,3V, no 5V:** los pull-up del módulo quedan a la tensión de VIN y el ESP32 no aguanta 5V en SDA/SCL. |
| SHT30 | GND | GND | |
| SHT30 | SDA | GPIO21 | I2C. Las sondas con cable (4 cables, sin plaquita) **no traen pull-up**: poner una resistencia de 4,7kΩ entre SDA y VIN y otra entre SCL y VIN. Sin eso lee a ratos (`Error leyendo el SHT30 (t=nan h=nan)`). |
| SHT30 | SCL | GPIO22 | |
| SHT30 | ADDR / ADR (si tiene) | Sin conectar | Libre o a GND → dirección 0x44; a VCC → 0x45. El firmware prueba las dos. ALERT / ALR también queda sin conectar. |
| Relé humidificador | DC+ | VIN / 5V | Relé de estado sólido, mismo modelo que el del extractor (G3MB-202P, 220V / 2A). **Va a 5V.** |
| Relé humidificador | DC− | GND | |
| Relé humidificador | CH1 | GPIO26 | Señal del humidificador. |
| Relé humidificador | Bornes de carga | Cable de fase del humidificador | Cortar el cable de fase y conectar un extremo a cada borne. **220V: hacerlo sin tensión y bien aislado.** Igual que en el extractor: hasta 2A, carga mínima de ~0,1A (~22W). |
| Relé extractor | DC+ | VIN / 5V | Relé de estado sólido de 1 canal (G3MB-202P, 220V / 2A). **Va a 5V:** con 3V3 no se activa del todo y el extractor gira sin fuerza. |
| Relé extractor | DC− | GND | |
| Relé extractor | CH1 | GPIO27 | Señal del extractor. |
| Relé extractor | Bornes de carga | Cable de fase del extractor | Cortar el cable de fase y conectar un extremo a cada borne. **220V: hacerlo sin tensión y bien aislado.** Soporta hasta 2A y pide una carga mínima de ~0,1A (~22W). No se puede probar con la continuidad del tester: solo conduce con 220V y el aparato conectado. |
| Relé calefacción | DC+ (VCC) | 3V3 | Módulo Tongling 3,3V DC (JQC-3FF-S-Z). |
| Relé calefacción | DC− (GND) | GND | |
| Relé calefacción | IN | GPIO25 | Señal del generador de calor. |
| Relé calefacción | COM + NO | Cable de fase del generador de calor | Cortar el cable de fase y conectar un extremo a COM y el otro a NO. **220V: hacerlo sin tensión y bien aislado.** Revisar que el consumo del calefactor no supere los 10A del relé. |
| Flotante (nivel de agua) | Cable 1 / Cable 2 | GPIO32 / GND | Da lo mismo cuál va a cada lado. El flotante usado **cierra el circuito cuando el agua está por debajo del nivel** y lo abre con nivel OK. Usa el pull-up interno, no lleva resistencia. |
| Botón BOOT | — | GPIO0 | Ya viene en la placa. Mantenerlo apretado al encender borra las credenciales WiFi. |

Se conecta **un solo sensor**, DHT22 o SHT30, y se elige cuál en **Configuración → Equipo → Sensor** (por defecto DHT22). El cambio se aplica sin reiniciar: el sensor se apaga y vuelve a prender con los pines del tipo elegido, y mientras tanto los controles siguen con la última lectura.

Los pines se definen en `src/main.cpp` (`DHT_PIN`, `SHT_SDA_PIN`, `SHT_SCL_PIN`, `SENSOR_POWER_PIN`, `HUMIDIFIER_PIN`, `EXTRACTOR_PIN`, `HEATER_PIN`, `FLOAT_PIN`, `RESET_PIN`).

Se usa el contacto **NO** (normalmente abierto) del relé de la calefacción, y los relés de estado sólido quedan abiertos sin señal, para que, si el ESP32 está apagado, el humidificador, el extractor y la calefacción queden apagados. Cada salida tiene su propio nivel de activación en `src/main.cpp`: el relé de la calefacción prende con señal baja (`HEATER_ACTIVE_HIGH = false`), y los relés de estado sólido del humidificador y el extractor prenden con señal alta (`HUMIDIFIER_ACTIVE_HIGH` y `EXTRACTOR_ACTIVE_HIGH` en `true`, aunque el módulo dice "low level trigger"). Si se cambia un módulo y el aparato funciona al revés (prende cuando el panel dice apagado), cambiar el valor de esa salida y volver a subir el firmware.

## Control de humedad

Desde la página se configuran el mínimo y el máximo de humedad y un interruptor **Control activo** que guarda al instante (se guardan en el ESP32 y sobreviven reinicios; por defecto activo, 85 % y 95 %):

- Control desactivado → humidificador apagado.

- Humedad por debajo del mínimo → humidificador encendido.
- Humedad igual o mayor al máximo → humidificador apagado.
- Entre los dos valores mantiene el estado anterior.
- Al guardar una configuración nueva se reevalúa desde cero: queda encendido solo si la humedad está por debajo del nuevo mínimo.
- Si el sensor deja de leer, se sigue usando la última lectura válida hasta **2 minutos** (el panel muestra `REINTENTANDO`); si en ese tiempo no vuelve, el humidificador se apaga por seguridad (`ERROR SENSOR`).

### Control inteligente (opcional)

En **Ajustar** está el interruptor **Control inteligente** (desactivado por defecto). Con él activo, el humidificador apunta al **medio** del rango prendiéndolo de a pulsos cortos en vez de tandas largas hasta el máximo:

1. **Aprendiendo** (unos 10 minutos, o con el botón **Volver a aprender**): funciona igual que arriba (mínimo y máximo) y, minuto a minuto, ajusta un modelo con mínimos cuadrados recursivos: cuánto sube la humedad por minuto de humidificador (contando el retardo hasta que la niebla llega al sensor) y cuánto se pierde por minuto. Pasa a regular cuando vio varios minutos prendido y apagado y el modelo tiene sentido.
2. **Regulando**: cada minuto calcula qué parte prender (por ejemplo 15 s de cada 60) para compensar lo que se pierde y acercarse al objetivo en unos 3 minutos. Pulsos de menos de 4 s no se hacen. El modelo se sigue ajustando siempre, así que se adapta solo si cambian la carpa, el clima o el humidificador. El panel muestra el % de cada minuto y lo aprendido.

- El mínimo y el máximo siguen siendo límites: por debajo del mínimo prende siempre y desde el máximo apaga siempre.
- Si lo aprendido deja de cerrar (el humidificador "no sube nada"), vuelve a aprender.
- Lo aprendido se guarda en el ESP32 cada 6 horas y sobrevive reinicios.
- En el **registro**: mientras aprende deja una línea por minuto (`Hum. aprende 3/10: prendido 45%, +1.2%, sube 5.8 pierde 2.4 %/min`) y, si tarda más, cada 10 minutos dice qué le falta. Regulando no registra cada pulso: cada 30 minutos deja un resumen (`Hum. regula: 38% prom, 27 pulsos/30 min, …`).
- **Tener en cuenta el extractor** (opcional, desactivado por defecto): también aprende cuánta humedad saca el extractor y, como conoce su ciclo, prende más justo cuando le toca prender. Sin esta opción, el efecto del extractor queda dentro de la pérdida promedio. El ciclo del extractor no cambia: se sigue configurando aparte.

## Calefacción

Se configuran la temperatura mínima y máxima (de 0 a 50 °C, en pasos de 0,5) y el interruptor **Control activo** (por defecto desactivado, 20 °C y 24 °C). El control apunta al **medio** entre la mínima y la máxima y se adapta solo a cada carpa y calefactor:

1. **Aprendiendo** (la primera vez, o con el botón **Volver a aprender**): funciona como la humedad, prende por debajo de la mínima y apaga al llegar a la máxima. En cada ciclo mide cuánto tarda la carpa en notar el calefactor (el retardo que la hace pasarse de la máxima), qué tan rápido sube prendido y qué tan rápido baja apagado. Después de 2 ciclos completos pasa a regular.
2. **Regulando**: un control PI prende el calefactor una parte de cada ventana (por ejemplo 40 s de cada 4 min) en vez de tandas largas, así nunca junta tanto calor como para pasarse. La ventana y los parámetros salen de lo que aprendió (reglas SIMC); la parte integral compensa sola los cambios de temperatura de afuera. El panel muestra la potencia (% de cada ventana).

Siempre se cumple:

- Control desactivado → calefacción apagada.
- Temperatura igual o mayor a la máxima → calefacción apagada; por debajo de la mínima → prendida.
- Si se sale del rango 3 veces en 3 horas, se asume que lo aprendido ya no sirve (se cambió el calefactor, la carpa, etc.) y vuelve a aprender.
- Lo aprendido se guarda en el ESP32 y sobrevive reinicios.
- En **Ajustar** también se carga la potencia del calefactor (por defecto 150 W); el historial la usa para estimar el consumo en kWh.
- Si el sensor deja de leer, se sigue usando la última lectura válida hasta **2 minutos**; si en ese tiempo no vuelve, la calefacción se apaga por seguridad.

## Extractor

Desde la página se configura un ciclo que alterna **tiempo apagado** y **tiempo encendido** (cada uno en segundos, minutos u horas, de 1 segundo a 24 horas), y un interruptor **Ciclo activo** que guarda al instante:

- El ciclo empieza siempre por la fase encendida (al activarlo, al guardar tiempos nuevos y al arrancar el ESP32).
- La configuración se guarda en el ESP32 y sobrevive cortes de luz. Por defecto: desactivado, 15 min apagado y 30 s encendido.
- La posición dentro del ciclo no se guarda: al volver la luz, el ciclo arranca de nuevo desde la fase encendida.
- Mientras el ESP32 se conecta al WiFi al arrancar, el extractor queda apagado; el ciclo empieza cuando ya está conectado.

En **Ajustar** también está **No prender con humedad baja** (desactivado por defecto), con una **humedad mínima para prender** (por defecto 80 %):

- Si la humedad está debajo del mínimo cuando le toca prender, el extractor queda **en espera** y no prende. Si ya estaba prendido, termina su fase prendida normalmente.
- El tiempo apagado sigue corriendo mientras tanto: cuando la humedad vuelve a llegar al mínimo, prende enseguida si ya le tocaba, o cuando le toque.
- Si el sensor deja de dar lecturas válidas por más de 2 min, se toma como humedad baja: el extractor no vuelve a prender hasta que el sensor responda.
- Si al activar el ciclo o guardar la humedad ya está baja, arranca en espera en vez de prendido.
- En el Registro aparece "Extractor en espera: humedad debajo de X %".

## Control de nivel de agua (flotante)

Un flotante en el tanque del humidificador avisa cuando el agua queda por debajo del nivel recomendado. En la tarjeta **Control de nivel de agua** del panel:

- El interruptor activa o desactiva el flotante. Desactivado (por defecto), el nivel de agua no se tiene en cuenta.
- En **Ajustar** se elige qué se apaga cuando el nivel está bajo: el **humidificador** (por defecto), el **extractor** o ambos.
- Con el nivel bajo, el humidificador queda apagado aunque la humedad esté baja, y el ciclo del extractor queda en pausa. Cuando se restablece el nivel, el humidificador retoma el control y el extractor reinicia el ciclo desde la fase encendida.
- El estado cambia recién cuando el flotante se queda quieto 3 s, para que el movimiento del agua no lo haga saltar. En el Registro aparece "Nivel de agua por debajo del recomendado" / "Nivel de agua restablecido".
- Si el cable del flotante se corta, el equipo lo toma como "nivel OK".
- Si se usa un flotante que funciona al revés (abre el circuito con el nivel bajo), cambiar `FLOAT_EMPTY_LEVEL` a `HIGH` en `src/main.cpp`.

Los avisos por Discord del nivel de agua se configuran en **⚙ Configuración → Notificaciones** (ver abajo).

## Notificaciones (Discord)

En **⚙ Configuración → Notificaciones** está todo lo que el equipo manda a Discord:

**Canal.** Es el webhook del canal donde llega todo.
1. En Discord: **Editar canal → Integraciones → Webhooks → Nuevo webhook → Copiar URL del webhook**.
2. Pegarlo y tocar **Probar aviso**: llega "🔔 Prueba de aviso". Después, **Guardar**.
3. Para cambiar de canal, pegar otro webhook y guardar. **Quitar** borra el webhook y no se manda nada más. El webhook se guarda en el equipo y el panel nunca lo muestra.

**Nivel de agua bajo.** Necesita el flotante activo. Viene activado.
- 🟠 **⚠️ Nivel de agua bajo**, cuando baja el nivel. Dice qué se apagó (humidificador o extractor) y avisa que hay que rellenar el tanque. También llega al arrancar si ya estaba bajo, por ejemplo después de un corte de luz.
- 🟡 **⏰ El agua sigue baja**, con las horas que lleva así, mientras siga bajo. La frecuencia se elige: no repetir, o cada 1, 2, 3, 4, 5 (por defecto), 6, 8, 12 o 24 h.
- 🟢 **✅ Nivel de agua restablecido**, cuando vuelve a estar bien, con cuánto tiempo estuvo bajo.

Los mensajes llegan como tarjetas de color (embeds), con el nombre del equipo como remitente. En el pie van la versión y la hora.

**Resumen semanal y resumen diario.** Cada uno se activa por separado. El semanal se manda un día y a una hora fijos, y el diario todos los días a una hora fija. La hora es la de Argentina (UTC−3). Cada resumen es una tarjeta con el período y los datos en columnas. El color muestra cómo anduvo el período:
- 🟢 verde: todo bien;
- 🟡 amarillo: hubo algo para revisar (nivel bajo, 10 min o más sin sensor, 30 min o más sin WiFi, o un reinicio que no fue por software ni por un corte de luz);
- 🟠 naranja: el agua está baja en este momento.

Cada resumen trae:
- 🌡️ temperatura y 💧 humedad: promedio, mínima y máxima;
- ⏱️ horas prendido del humidificador, la calefacción y el extractor;
- 🚰 nivel de agua: cuántas veces bajó y cuánto tiempo estuvo bajo;
- 🖥️ equipo: arranques (y el motivo del último que no fue por software), reinicios y tiempo sin lecturas del sensor, tiempo sin WiFi, tiempo encendido y versión.

Temperatura, humedad y horas prendido salen del **historial de InfluxDB** (de los últimos 7 días o de las últimas 24 h), así que hace falta tenerlo configurado. Si no está, el resumen sale igual, pero sin esos datos. Lo demás lo cuenta el propio equipo: lo guarda cada 30 min y lo conserva si se corta la luz. Cada resumen pone en cero sus contadores al mandarse.

- Al activar un resumen o cambiarle la hora, el primero sale en el próximo horario. Si a esa hora el equipo estaba apagado o sin WiFi, lo manda apenas pueda, con hasta 12 h de atraso. Si los dos coinciden, primero sale el semanal.
- **Enviar resumen ahora** manda uno de prueba y no pone en cero los contadores.
- Si Discord no responde, se reintenta cada minuto, y el error se ve en el Registro y en la tarjeta. El control no se frena.

## Primer uso

1. Subir el firmware y abrir el monitor serie:
   ```
   ./upload-and-monitor.sh
   ```
2. En el monitor serie aparece el nombre del equipo, por ejemplo `Dispositivo: kallampa-a1b2c3`. Conectarse a la red WiFi con ese nombre (clave `12345678`). Se abre el portal de configuración; si no, entrar a `http://192.168.4.1`.
3. Elegir la red WiFi de la casa e ingresar su clave.
4. Abrir `http://kallampa-a1b2c3.local/` (o la IP que aparece en el monitor serie).

Si al arrancar no logra conectarse a la red guardada (por ejemplo, después de un corte de luz, cuando el router todavía no volvió), lo reintenta 3 veces de hasta 15 s cada una. Si falla las 3 veces, abre el portal (con el nombre del equipo) durante 3 minutos y después se reinicia para volver a intentar.

## Actualizar por WiFi (OTA)

Después de la primera carga por USB, las versiones nuevas se pueden subir por WiFi desde la PC:

```
./upload-ota.sh carpa-1 carpa-2          # a esos equipos (nombre o IP)
./upload-ota.sh                          # busca los controladores de la red y pregunta antes de subir
```

- Compila una sola vez y sube a cada equipo en orden; al final muestra un resumen (OK / ERROR por equipo). Si uno falla, sigue con el siguiente.
- La PC tiene que estar en la misma WiFi y el equipo prendido. Sin argumentos, busca los equipos por mDNS (`avahi-browse`, si está instalado) o preguntando a cada IP de la red local.
- Durante la actualización (30–60 s) se **apagan el humidificador, la calefacción y el extractor**; al terminar el equipo se reinicia y vuelve a controlar solo. En el Registro aparece "Inicio (motivo: reinicio por software)".
- Si la actualización falla, el equipo sigue con la versión anterior.
- La versión que corre cada equipo (hash de git y fecha de compilación) se ve en la tarjeta **Dispositivo** del panel.
- **Sin clave:** cualquiera en la misma WiFi podría subirle un firmware. Usarlo solo en redes de confianza.
- **Importante:** para tener lugar para dos versiones del programa se usa la tabla de particiones `min_spiffs.csv`. Los equipos que tenían un firmware anterior a este cambio necesitan **una última carga por USB** (`./upload-and-monitor.sh`); la WiFi y la configuración guardadas se conservan. `upload-and-monitor.sh` sigue sirviendo para emergencias.

## Varios controladores

Se pueden tener varios equipos andando en la misma WiFi:

- Cada equipo arranca con un nombre único, `kallampa-XXXXXX`, donde `XXXXXX` sale de la MAC del chip. Ese nombre es su dirección (`http://kallampa-XXXXXX.local`) y el nombre de su red de configuración WiFi.
- Desde la tarjeta **Dispositivo** del panel se le puede poner otro nombre, por ejemplo `carpa-1` → `http://carpa-1.local`. Solo letras minúsculas, números y guiones (1 a 32). El cambio es inmediato y se guarda en el ESP32.
- La tarjeta **Dispositivos**, arriba de todo, muestra todos los controladores de la red con su temperatura, humedad y qué aparatos tienen prendidos (HUM, CAL, EXT). Cada nombre es un link a su panel. Los equipos se encuentran solos por mDNS; uno nuevo puede tardar hasta 30 s en aparecer.
- Cada equipo se configura desde su propio panel.
- Los equipos se anuncian en la red con el servicio mDNS `_kallampa._tcp`. Los que tengan un firmware anterior al cambio de nombre (se llamaban `fungi-XXXXXX` y usaban `_fungi._tcp`) no aparecen en la lista hasta actualizarlos; al actualizarlos, si nunca se renombraron, pasan a llamarse `kallampa-XXXXXX` (los renombrados, como `carpa-1`, conservan su nombre).

## Historial (InfluxDB)

Cada equipo puede guardar su historial en una base **InfluxDB 2.x**: temperatura y humedad cada tantos minutos (campo **Cada (minutos)**, de 1 a 60; por defecto 5) y cuántos segundos estuvieron encendidos el humidificador y la calefacción en cada intervalo. Se configura desde la tarjeta **Historial (InfluxDB)** del panel, en cualquier momento después de configurar el equipo.

### Preparar InfluxDB Cloud (recomendado)

1. Crear una cuenta gratis en InfluxDB Cloud y anotar la **URL de la región** (por ejemplo `https://us-east-1-1.aws.cloud2.influxdata.com`) y el nombre de la **organización** (suele ser el email de la cuenta).
2. **Load Data → Buckets → Create Bucket**: por ejemplo `cultivo`, con **Delete data: older than 7 days**. Así InfluxDB borra solo lo que tenga más de una semana.
3. **Load Data → API Tokens → Generate API Token → Custom API Token**: permiso de **lectura y escritura** sobre ese bucket (la lectura sirve para mostrar gráficos en el panel más adelante). Copiar el token, se ve una sola vez.
4. En el panel del equipo: completar URL, organización, bucket y token, activar **Guardar historial**, **Guardar** y después **Probar envío**. Tiene que decir "Envío correcto".

Alternativa local con Docker: `docker run -d -p 8086:8086 -v influxdb:/var/lib/influxdb2 influxdb:2`, hacer el setup inicial en `http://localhost:8086` (ahí se crean la organización y un bucket; ponerle retención de 7 días) y usar `http://<IP de esa PC>:8086` como URL.

### Qué se guarda

```
ambiente,device=carpa-1,id=0c2cc8 temperatura=21.3,humedad=85.2 <epoch>
actuadores,device=carpa-1,id=0c2cc8 humidificador_seg=120i,calefaccion_seg=0i,extractor_seg=60i <epoch>
```

- `device` es el nombre del equipo; `id` sale de la MAC y no cambia aunque se renombre.
- `ambiente` se omite si en ese momento la lectura del sensor es inválida.
- `humidificador_seg` / `calefaccion_seg` / `extractor_seg` son los segundos encendido dentro de cada intervalo: sumándolos se obtiene el tiempo total de cualquier período.
- La hora se toma por NTP (UTC). Hasta sincronizarla, no se toman muestras.
- Si no hay conexión o InfluxDB no responde, las muestras quedan en la RAM del equipo (hasta ~12 h, máximo 144 muestras) y se envían en el próximo intento. Se pierden si el ESP32 se reinicia.
- El envío es por `https` cifrado pero sin verificar el certificado del servidor.
- El token nunca se devuelve al panel: para cambiarlo se escribe uno nuevo; si el campo queda vacío se mantiene el guardado.

### Estado del equipo (monitoreo)

En cada envío se agrega un punto `estado` con cómo está el equipo en ese momento. No se guarda en la cola: si no hay conexión no se manda, así que **que llegue es el latido**. Si el último `estado` tiene más de `2 × intervalo_min` minutos, el equipo está desconectado.

| Campo | Qué es |
|---|---|
| `online` | Siempre `1` (para consultar el latido) |
| `intervalo_min` | Cada cuántos minutos envía (para calcular cuándo está desconectado) |
| `uptime_s` | Segundos desde que arrancó; si baja, se reinició |
| `reset` | Motivo del último arranque (corte de luz, watchdog, brownout…) |
| `fw` | Versión del firmware |
| `rssi` | Señal WiFi en dBm (debajo de −80 es mala) |
| `heap_libre` / `heap_min` | RAM libre ahora y la mínima desde el arranque (si baja sin parar, hay una fuga) |
| `pendientes` | Muestras atrasadas en la cola (mayor a 0 = hubo cortes de red) |
| `sensor_ok` | Hay lectura válida del sensor |
| `agua_vacia` | Tanque vacío (solo con el flotante activado) |
| `hum_on` / `calef_on` / `ext_on` | Cada relé prendido ahora |
| `hum_min` / `hum_max` / `temp_min` / `temp_max` | Rangos configurados (para dibujar la banda en los gráficos) |
| `hum_pot` / `calef_pot` | % de potencia que está usando cada control |
| `hum_aprendiendo` / `calef_aprendiendo` | El control todavía está aprendiendo cómo responde la carpa |

Tags: `device`, `id` y `sensor` (`dht22` o `sht30`). Para leerlo desde otra app, crear en InfluxDB un token **solo de lectura** del bucket; no usar el del equipo.

Ejemplos de consulta (Flux), en **Data Explorer → Script Editor**:

```flux
// Temperatura y humedad de la última semana de un equipo
from(bucket: "cultivo")
  |> range(start: -7d)
  |> filter(fn: (r) => r._measurement == "ambiente" and r.device == "carpa-1")

// Horas encendido por día del humidificador, la calefacción y el extractor
from(bucket: "cultivo")
  |> range(start: -7d)
  |> filter(fn: (r) => r._measurement == "actuadores" and r.device == "carpa-1")
  |> aggregateWindow(every: 1d, fn: sum)
  |> map(fn: (r) => ({ r with _value: float(v: r._value) / 3600.0 }))

// Último estado de cada equipo (para ver si está conectado: comparar _time con ahora)
from(bucket: "cultivo")
  |> range(start: -2h)
  |> filter(fn: (r) => r._measurement == "estado")
  |> last()
```

## Gráficos

La tarjeta **Calefacción · historial** (debajo de la de Calefacción) muestra la temperatura de la última **1 h, 2 h, 6 h, 24 h o 7 días** en barras:

- **Barra azul:** en esa ventana la calefacción estuvo prendida. **Barra gris:** estuvo apagada.
- Las líneas punteadas son la mínima y la máxima configuradas.
- Pasando el mouse (o tocando) una barra se ve la hora, la temperatura promedio y cuántos minutos estuvo prendida.
- En la pestaña **Humedad** las barras son la humedad (azul = humidificador prendido) y la **línea ámbar**, con su eje a la derecha, son los minutos que estuvo prendido el extractor en cada ventana. Antes de que se registrara el extractor la línea no aparece.
- Cada barra es una ventana de 1 min (1 h, 2 h y 6 h), 5 min (24 h) o 30 min (7 d), o el intervalo de muestreo si es mayor. Para ver bien 1 h y 2 h conviene muestrear cada 1 min (con 5 min, 1 h son solo 12 barras).

Debajo, la **tabla de ciclos** (un ciclo = una racha de calefacción prendida), para entender cuánto calienta y cuánto mantiene:

| Columna | Qué es |
|---|---|
| Prendida | Tiempo que estuvo prendida en ese ciclo |
| Sube | Temperatura al empezar → la más alta alcanzada, incluida la que sigue subiendo después de apagarse (inercia) |
| °C/min prendida | Cuánto sube por minuto mientras está prendida |
| Se mantuvo | Cuánto tardó, desde que se apagó, en volver a necesitar calefacción |
| Cae | Cuántos °C por hora pierde desde el pico hasta volver a prender |

La última fila es el promedio. Los valores son aproximados al tamaño de la ventana: para más detalle, bajar el intervalo de muestreo (por ejemplo a 1 min) en la tarjeta Historial.

Los datos se leen de InfluxDB a través del propio ESP32 (el token no sale del equipo), así que hace falta el historial configurado y un token con permiso de **lectura** además de escritura. El gráfico no usa librerías externas: funciona aunque el celular no tenga internet, siempre que el ESP32 sí lo tenga.

## Registro

La tarjeta **Registro**, al final del panel, muestra los últimos 100 mensajes del equipo, los mismos que salen por el monitor serie: arranque, conexión WiFi, cambios de configuración, cuándo se prenden y apagan los aparatos y errores del sensor. Se actualiza cada 5 s.

- El primer mensaje indica el **motivo del último reinicio** (corte de luz, cuelgue, caída de tensión, etc.).
- Los mensajes repetidos seguidos se agrupan con un contador (por ejemplo `Error leyendo el DHT22 (t=nan h=nan) ×37`).
- Los errores se ven en naranja.
- **Pausar** congela la lista para leer tranquilo; **Copiar** copia todo el registro al portapapeles.
- Se guardan en RAM, así que **se borran al reiniciar** el ESP32.
- Los mensajes internos de WiFiManager (`*wm:...`) solo se ven por el monitor serie.

## Endpoints

| Ruta | Respuesta |
|---|---|
| `/` | Página con temperatura y humedad en vivo |
| `/status` | `{"status":"OK"}` |
| `GET /device` | Este equipo: `{"id":"a1b2c3","name":"carpa-1","version":"039601a 2026-09-24 13:43","ip":"192.168.1.142","sensor":"dht22"}` (`sensor`: `"dht22"` o `"sht30"`) |
| `POST /device` | Parámetros de formulario `name` y `sensor` (`dht22` o `sht30`), los dos opcionales; cambia el nombre y/o el sensor (400 si no es válido) |
| `GET /logs?since=<seq>` | Registro: `{"now":123456,"last":42,"entries":[{"seq":42,"ms":120000,"repeat":1,"text":"Extractor ENCENDIDO"}]}` con los mensajes posteriores a `since` (`now` y `ms` son milisegundos desde el arranque) |
| `GET /history-config` | Historial: `{"enabled":true,"url":"…","org":"…","bucket":"…","tokenSet":true,"intervalMin":5,"pending":0,"lastOk":1760000000,"lastError":""}` (el token nunca se devuelve) |
| `POST /history-config` | Parámetros de formulario `enabled` (`1`/`0`), `url`, `org`, `bucket`, `token` (vacío = mantener el guardado) e `interval` (minutos, 1–60); 400 si no es válida |
| `GET /history?range=1h\|2h\|6h\|24h\|7d&kind=temp\|hum` | CSV de InfluxDB por ventana con `_time` y, con `kind=temp` (por defecto), `temperatura` (promedio) y `calefaccion_seg` (suma); con `kind=hum`, `humedad`, `humidificador_seg` y `extractor_seg`; el header `X-Window-Min` indica el tamaño de la ventana. 409 si el historial no está configurado, 502 si InfluxDB responde error |
| `POST /history-test` | Toma una muestra y la envía ya; responde el estado o `{"error":"…"}` con el motivo |
| `GET /devices` | Controladores encontrados en la red, este primero: `[{"name":"carpa-1","ip":"…","self":true}, …]` |
| `/sensors` | `{"temperature":24.3,"humidity":81.2,"ok":true,"retrying":false,"humidifier":false,"heater":false,"extractor":true,"extractorPaused":false,"extractorWaitingHum":false,"extractorRemaining":12,"extractorRemainingMs":11450,"water":"ok"}` (`ok`: hay una lectura válida de hace menos de 2 min; `retrying`: la última lectura falló y se usa la anterior; `extractorRemaining`: segundos hasta el próximo cambio (redondeado para arriba), `null` si el ciclo está desactivado, en pausa o en espera; `extractorRemainingMs`: lo mismo en milisegundos, que usa el panel para que la cuenta regresiva cambie justo con el relé; `extractorPaused`: ciclo en pausa por falta de agua; `extractorWaitingHum`: le toca prender pero espera que suba la humedad; `water`: `"ok"`, `"empty"` (nivel por debajo del recomendado) o `null` si el flotante está desactivado). Permite lecturas desde otros equipos (CORS) |
| `GET /config` | Control de humedad: `{"enabled":true,"humMin":85,"humMax":95}` |
| `POST /config` | Parámetros de formulario `enabled` (`1`/`0`, opcional), `humMin` y `humMax`; responde la config guardada o 400 si no es válida |
| `GET /heater` | `{"enabled":false,"tempMin":20.0,"tempMax":24.0}` |
| `POST /heater` | Parámetros de formulario `enabled` (`1`/`0`), `tempMin` y `tempMax` (0 a 50); responde la config guardada o 400 si no es válida |
| `GET /extractor` | `{"enabled":true,"offSec":900,"onSec":30,"humEnabled":false,"humMin":80}` |
| `POST /extractor` | Parámetros de formulario `enabled` (`1`/`0`), `offSec` y `onSec` (1 a 86400), y opcionales `humEnabled` (`1`/`0`) y `humMin` (0 a 100); responde la config guardada o 400 si no es válida |
| `GET /float` | Flotante: `{"enabled":true,"cutHum":true,"cutExt":false,"water":"ok"}` |
| `POST /float` | Parámetros de formulario `enabled`, `cutHum` y `cutExt` (`1`/`0`); responde la config guardada |
| `GET /notify` | Notificaciones: `{"discordSet":true,"lastError":"","water":true,"reminderH":5,"history":true,"weekly":{"enabled":true,"day":1,"time":"09:00","last":1763380800,"next":1763985600},"daily":{"enabled":false,"time":"09:00","last":null,"next":null}}` (`day`: 0 = domingo … 6 = sábado; `last`/`next` en epoch; nunca devuelve el webhook) |
| `POST /notify` | Parámetros opcionales (lo que no viene queda igual): `discordUrl` (webhook de Discord), `clearDiscord=1` (lo borra), `water` (`1`/`0`), `reminderH` (0–24, 0 = no repetir), `weekly`, `weeklyDay` (0–6), `weeklyTime` (`HH:MM`), `daily`, `dailyTime` (`HH:MM`); responde lo mismo que `GET /notify` |
| `POST /notify/test` | Manda un mensaje de prueba al `discordUrl` del formulario (sin guardarlo) o, si viene vacío, al guardado |
| `POST /notify/summary` | `kind=week` o `kind=day`: manda ese resumen ahora (de prueba, no pone en cero los contadores) |
