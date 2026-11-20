# Brief: dashboard de monitoreo de carpas (para el agente del front-end)

## Contexto

Hay dos controladores ESP32 de cultivo de hongos (firmware en este repo, `src/main.cpp`):

| `device` | `id` | Sensor | Uso |
|---|---|---|---|
| `fungi-colonizacion` | `0c2cc8` | DHT22 | Carpa de colonización |
| `fungi-fructificacion` | `d2d0e0` | SHT30 | Carpa de fructificación |

Cada uno controla humidificador, calefacción y extractor (relés) y tiene un flotante de nivel de agua. **Cada 1 minuto** escriben en InfluxDB Cloud (2.x, consultas en Flux):

- URL: `https://us-east-1-1.aws.cloud2.influxdata.com`
- Org: `teocoop`
- Bucket: **`carpa-colonizacion`**: lo usan **los dos** equipos. Se filtra por el tag `device` (o `id`, que no cambia si se renombra el equipo).
- Token: pedírselo al usuario. Tiene que ser un token **solo lectura** de ese bucket, no el que usan los equipos.

El dashboard es una app front-end que lee InfluxDB para mostrar el estado actual, gráficos y si cada equipo está conectado.

## Modelo de datos (line protocol, precisión en segundos, UTC)

```
ambiente,device=fungi-colonizacion,id=0c2cc8 temperatura=21.3,humedad=85.2 <epoch>
actuadores,device=fungi-colonizacion,id=0c2cc8 humidificador_seg=12i,calefaccion_seg=0i,extractor_seg=0i <epoch>
estado,device=fungi-colonizacion,id=0c2cc8,sensor=dht22 online=1i,intervalo_min=1i,uptime_s=3600i,fw="affcdb3 2026-11-20 15:16",reset="encendido o corte de luz",rssi=-62i,heap_libre=180000i,heap_min=150000i,pendientes=0i,sensor_ok=true,agua_vacia=false,hum_on=true,calef_on=false,ext_on=false,hum_min=85i,hum_max=95i,temp_min=20.0,temp_max=24.0,calef_pot=0.0,hum_pot=40.0,calef_aprendiendo=false,hum_aprendiendo=false <epoch>
```

### `ambiente` (una vez por intervalo)
- `temperatura` (float, °C) y `humedad` (float, %). **No se escribe** si en ese momento el sensor falla.

### `actuadores` (una vez por intervalo)
- `humidificador_seg`, `calefaccion_seg`, `extractor_seg` (int): segundos que estuvo prendido **dentro de ese intervalo**. Para obtener el tiempo total de un período se suman. El % de uso es `sum(seg) / segundos de la ventana`.
- Si el equipo pierde conexión, estas muestras quedan en cola (hasta ~12 h) y llegan después con su hora original.

### `estado` (una vez por envío exitoso; el latido)
No va a la cola: **solo existe si el equipo pudo enviar en ese momento**. Que no haya `estado` reciente = desconectado. Existe recién desde el 2026-11-20; antes no hay datos de `estado`.

| Campo | Tipo | Significado |
|---|---|---|
| `online` | int | Siempre 1 |
| `intervalo_min` | int | Minutos entre envíos. **Desconectado** si `now - último _time > 2 × intervalo_min` |
| `uptime_s` | int | Segundos desde el arranque. Si baja respecto del punto anterior, hubo un reinicio |
| `reset` | string | Motivo del último arranque: `encendido o corte de luz`, `reinicio por software`, `cuelgue (error del programa)`, `cuelgue (watchdog)`, `caída de tensión (brownout)`, `botón de reset`, `desconocido` |
| `fw` | string | Versión del firmware (`<git hash> <fecha>`) |
| `rssi` | int | Señal WiFi en dBm. > −67 buena, −67 a −80 regular, < −80 mala |
| `heap_libre` / `heap_min` | int | Bytes de RAM libre ahora / mínimo desde el arranque. Si `heap_libre` baja sostenidamente, hay una fuga |
| `pendientes` | int | Muestras atrasadas en cola. > 0 = venía sin conexión |
| `sensor_ok` | bool | Hay lectura válida del sensor |
| `agua_vacia` | bool | Tanque vacío. **Puede faltar** (el campo solo existe si el flotante está activado en ese equipo) |
| `hum_on` / `calef_on` / `ext_on` | bool | Relé prendido en este momento |
| `hum_min` / `hum_max` | int | Rango objetivo de humedad (%) |
| `temp_min` / `temp_max` | float | Rango objetivo de temperatura (°C) |
| `hum_pot` / `calef_pot` | float | % de potencia que está usando cada control (0–100) |
| `hum_aprendiendo` / `calef_aprendiendo` | bool | El control adaptativo todavía está aprendiendo la carpa |

Tags de `estado`: `device`, `id`, `sensor` (`dht22`/`sht30`).

## Consultas Flux de referencia

Cambiar `fungi-colonizacion` por el equipo, o sacar el filtro de `device` para traer los dos.

```flux
// 1. Último estado de cada equipo, una fila por equipo con todos los campos como columnas
from(bucket: "carpa-colonizacion")
  |> range(start: -24h)
  |> filter(fn: (r) => r._measurement == "estado")
  |> last()
  |> pivot(rowKey: ["_time"], columnKey: ["_field"], valueColumn: "_value")
// online = (now - _time) <= 2 * intervalo_min minutos. Si no vuelve fila: sin datos en 24 h → offline.

// 2. Temperatura y humedad (para gráficos). Elegir every según el rango: 1h→1m, 24h→5m, 7d→30m
from(bucket: "carpa-colonizacion")
  |> range(start: -24h)
  |> filter(fn: (r) => r._measurement == "ambiente" and r.device == "fungi-colonizacion")
  |> aggregateWindow(every: 5m, fn: mean, createEmpty: false)
  |> pivot(rowKey: ["_time"], columnKey: ["_field"], valueColumn: "_value")

// 3. % de tiempo prendido de cada actuador por hora
from(bucket: "carpa-colonizacion")
  |> range(start: -24h)
  |> filter(fn: (r) => r._measurement == "actuadores" and r.device == "fungi-colonizacion")
  |> aggregateWindow(every: 1h, fn: sum, createEmpty: false)
  |> map(fn: (r) => ({ r with _value: float(v: r._value) / 36.0 }))   // seg/3600*100

// 4. Rangos objetivo en el tiempo (bandas de los gráficos)
from(bucket: "carpa-colonizacion")
  |> range(start: -24h)
  |> filter(fn: (r) => r._measurement == "estado" and r.device == "fungi-colonizacion"
      and (r._field == "temp_min" or r._field == "temp_max" or r._field == "hum_min" or r._field == "hum_max"))
  |> aggregateWindow(every: 5m, fn: last, createEmpty: false)
  |> pivot(rowKey: ["_time"], columnKey: ["_field"], valueColumn: "_value")

// 5. Salud: RSSI y heap
from(bucket: "carpa-colonizacion")
  |> range(start: -7d)
  |> filter(fn: (r) => r._measurement == "estado" and r.device == "fungi-colonizacion"
      and (r._field == "rssi" or r._field == "heap_libre"))
  |> aggregateWindow(every: 30m, fn: mean, createEmpty: false)

// 6. Cantidad de reinicios en 7 días
from(bucket: "carpa-colonizacion")
  |> range(start: -7d)
  |> filter(fn: (r) => r._measurement == "estado" and r._field == "uptime_s")
  |> difference()
  |> filter(fn: (r) => r._value < 0)
  |> count()

// 7. Disponibilidad (% de minutos con latido) en 24 h
from(bucket: "carpa-colonizacion")
  |> range(start: -24h)
  |> filter(fn: (r) => r._measurement == "estado" and r._field == "online")
  |> count()
// disponibilidad = count / (1440 / intervalo_min) * 100
```

Pista de Flux: **no** hacer `group()` antes de `pivot` cuando se mezclan campos de distinto tipo (bool/string/int/float), porque choca el esquema de `_value`. Las consultas de arriba ya lo evitan.

Endpoint: `POST {url}/api/v2/query?org=teocoop`, headers `Authorization: Token <token>`, `Content-Type: application/vnd.flux`, `Accept: application/csv`, body = la consulta. La respuesta viene en CSV anotado; usar el cliente oficial `@influxdata/influxdb-client` (browser/Node) en vez de parsearlo a mano.

## Plan del dashboard

### Arquitectura
- **Recomendado:** un backend chico (o API routes del framework que ya use la app) que guarde el token y exponga endpoints JSON propios (`/api/devices`, `/api/devices/:id/series?range=24h`). El navegador nunca ve el token y se evitan problemas de CORS con InfluxDB Cloud.
- Si la app es 100 % estática y se decide llamar a Influx directo: usar un token de solo lectura, sabiendo que cualquiera que abra la app lo puede ver, y comprobar primero que el CORS lo permite.
- Refresco: estado cada 30–60 s (los datos llegan cada 1 min), gráficos cada 5 min o al cambiar el rango.

### Pantallas
1. **Resumen (inicio):** una tarjeta por equipo con:
   - punto verde/rojo de conectado y "visto hace X min"
   - temperatura y humedad actuales, coloreadas según estén dentro o fuera del rango objetivo
   - íconos de humidificador, calefacción y extractor prendidos
   - agua OK o vacía (ocultar si falta `agua_vacia`)
   - sensor OK o caído
2. **Detalle de equipo:**
   - selector de rango: 1 h / 24 h / 7 d
   - gráfico de temperatura con banda `temp_min`–`temp_max` y franjas donde la calefacción estuvo prendida
   - gráfico de humedad con banda `hum_min`–`hum_max` y franjas del humidificador y el extractor
   - barras del % de uso por hora de cada actuador
   - potencia actual (`hum_pot`, `calef_pot`) y si está aprendiendo
3. **Salud:**
   - RSSI en el tiempo y su calidad
   - heap en el tiempo
   - uptime, reinicios en 7 d y motivo del último
   - versión de firmware (avisar si los equipos tienen versiones distintas)
   - disponibilidad en 24 h
   - `pendientes` > 0 = viene de un corte

### Reglas de alerta (visuales, calculadas en el front o el backend)
| Alerta | Condición |
|---|---|
| Desconectado | sin `estado` en `2 × intervalo_min` |
| Sensor caído | `sensor_ok == false` |
| Sin agua | `agua_vacia == true` |
| Fuera de rango | temp o hum fuera de su rango por más de 15 min (configurable) |
| WiFi débil | `rssi < -80` |
| Reinicio inesperado | `uptime_s` bajó y `reset` es cuelgue o brownout |
| Posible fuga de RAM | `heap_libre` < 40 KB o bajando sostenidamente |

### Orden de trabajo sugerido
1. Conexión a Influx (backend + token en variable de entorno) y la consulta 1 → tarjetas del resumen con online/offline. **Primer entregable.**
2. Gráficos de temperatura y humedad con bandas (consultas 2 y 4) + selector de rango.
3. Uso de actuadores (consulta 3).
4. Sección Salud (consultas 5–7).
5. Reglas de alerta y badges.
6. Pruebas: desenchufar un equipo y verificar que pasa a "Desconectado" en ≤ 2 min; desactivar un sensor; comprobar con un equipo sin `agua_vacia`.

### Casos borde a manejar
- Tramos sin datos (equipo apagado): mostrar hueco, no unir la línea (`createEmpty: false` + cortar la serie en saltos > 2 intervalos).
- Las muestras de `ambiente`/`actuadores` pueden llegar tarde (cola tras un corte): refrescar el rango completo, no solo "lo nuevo".
- `intervalo_min` puede cambiar (configurable 1–60 en el equipo): leerlo siempre del último `estado`, no hardcodear 1.
- Horas en UTC en Influx; mostrar en hora de Argentina (UTC−3).
- No hay `estado` anterior al 2026-11-20.
