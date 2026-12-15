# Guía del proyecto: red de estaciones meteorológicas con coordinador ESP32 e IA en el borde

**Curso:** Diseño e Implementación de Sistemas Embebidos — Maestría en Ingeniería, Universidad del Valle
**Docente:** Edison Enríquez, M.Sc. · **Equipo:** `jhonbrandol` · **Autor:** Jhon Brandol Muñoz
**Sitio de instalación:** Tumaco, Nariño (Pacífico colombiano)
**Plataforma:** ESP32 (DevKit-C), ESP-IDF 6.1, FreeRTOS SMP (2 núcleos), PlatformIO, simulación en Wokwi

Esta guía reúne **todo lo que se hizo en el proyecto, por qué y dónde está en el código**, para escribir el informe, preparar la exposición y repetir cada prueba. Los valores marcados como *por medir* salen del simulador o de la placa (ver la sección 10).

---

## 1. Qué hace el sistema

Cuatro estaciones meteorológicas miden el microclima. Las estaciones 2, 3 y 4 envían sus datos por LoRa a la estación 1, que es el **coordinador**. El coordinador:

1. mide sus propios sensores;
2. recibe y valida las tramas LoRa de las otras tres estaciones (CRC-16);
3. pasa **cada medición por una red neuronal (autoencoder)** que detecta datos anómalos (sensor dañado, valor imposible);
4. **re-entrena esa red dentro del propio ESP32** con los datos que va guardando, para adaptarse al clima del sitio;
5. guarda todo en una **microSD** y, si se cae internet, guarda los mensajes y los reenvía cuando vuelve la red;
6. publica por **MQTT** (WiFi) y sirve un **tablero web** que se ve en el celular;
7. publica cada 30 s un **latido** con la salud del sistema: pila de cada tarea, carga de cada núcleo, pérdidas, tiempos de la IA y uso de la microSD.

```
 Estación 2 ──LoRa──┐
                    ├──► Estación 1 = COORDINADOR ESP32 ──WiFi/MQTT──► broker del curso ──► panel
 Estación 3 ──LoRa──┤     (sensores + IA + re-entreno       (lab/jhonbrandol/...)
 Estación 4 ──LoRa──┘
                           + microSD + tablero web)  ──HTTP──► celular / navegador
```

En Wokwi no hay módulos LoRa: el LoRa se **simula sobre MQTT** (tema `lab/jhonbrandol/lora_sim`), con la misma trama binaria y el mismo CRC que usaría el radio SX1276 real (`src/radio_sx1276.c` ya está escrito para la placa física).

---

## 2. Hardware y pines

| Elemento | Pin(es) ESP32 | Notas |
|---|---|---|
| DHT22 (temperatura y humedad del aire) | GPIO 4 | lectura cada ≥ 2 s |
| DS18B20 (temperatura del suelo, 1-Wire) | GPIO 13 | conversión de 750 ms |
| LDR (luz) | GPIO 34 (ADC1_CH6) | ADC1: el ADC2 lo usa el WiFi |
| MQ-2 (gases) | GPIO 35 (ADC1_CH7) | |
| Pluviómetro de balancín (botón en Wokwi) | GPIO 27 | interrupción; 0,2794 mm por volteo |
| Anemómetro de cazoletas | GPIO 33 | contador de pulsos por hardware (PCNT); 2,4 km/h por Hz |
| Generador de viento simulado (solo Wokwi) | GPIO 25 → cable → GPIO 33 | |
| LED de estado (R10) | GPIO 32 | fijo = conectado; parpadea = sin red |
| microSD (SPI) | SCK 18, MISO 19, MOSI 23, CS 17 | comparte el bus SPI2 con el LoRa |
| LoRa SX1276 (placa física) | SCK 18, MISO 19, MOSI 23, CS 5, RST 14, DIO0 26 | |

El diagrama de Wokwi está en `diagram.json` (coordinador) y en `wokwi/estacion2`, `wokwi/estacion3`, `wokwi/estacion4` y `wokwi/traza`.

**Memoria flash:** 4 MB con una partición de programa de 3 MB (`particiones.csv`, `sdkconfig.defaults`). Con la partición de 1 MB por defecto el programa ya no cabía (iba al 93,5 %).

**Uso de memoria medido al compilar (con IA, re-entreno, microSD y web):**

| Firmware | RAM estática | Flash |
|---|---|---|
| Coordinador (estación 1) | 73 584 B (22,5 % de 320 KB) | 1 117 101 B (35,5 % de 3 MB) |
| Estaciones 2, 3 y 4 | 39 464 B (12,0 %) | ≈ 935 KB (29,7 %) |

---

## 3. Tareas de FreeRTOS y uso de los dos núcleos

El ESP32 tiene dos núcleos. Se reparten así (todas las tareas están fijadas a un núcleo con `xTaskCreatePinnedToCore`):

- **Núcleo 0 (comunicación):** WiFi, MQTT, servidor web, microSD, LED.
- **Núcleo 1 (adquisición e IA):** muestreo, pluviómetro, recepción LoRa, inferencia y re-entrenamiento.

Así la IA y el muestreo no compiten por la CPU con la pila de red.

| Tarea | Prioridad | Núcleo | Qué hace | Archivo |
|---|---|---|---|---|
| `pluvio` | 5 | 1 | la ISR del pluviómetro da un semáforo; la tarea aplica antirrebote y cuenta | `sensores.c` |
| `muestreo` | 4 | 1 | la alarma del GPTimer la despierta; lee sensores y anemómetro y encola | `main.c` |
| `rx_lora` | 4 | 1 | recibe tramas, valida CRC, detecta pérdidas, responde con la configuración | `main.c` |
| `ia` | 3 | 1 | saca de la cola, corre el autoencoder y pasa a `cola_nube` | `main.c`, `modelo_ia.c` |
| `reentreno` | 1 (la más baja) | 1 | re-entrena el autoencoder con los datos de la microSD | `reentreno.c` |
| `nube` | 3 | 0 | publica por MQTT; sin red, a la microSD; arma el latido | `main.c`, `nube.c` |
| `sd` | 2 | 0 | dueña de la microSD: registro CSV y reenvío de pendientes | `almacen.c` |
| `indicador` | 1 | 0 | LED de estado | `indicador.c` |
| `radio` | 3 | 1 | **(estaciones 2, 3 y 4)** transmite por LoRa y escucha la configuración | `main.c` |

Cuando se graba la traza de SystemView el firmware corre en un solo núcleo, y todo pasa al núcleo 0 (`NUCLEO_APP` en `config.h`).

**Carga de cada núcleo:** `src/monitor.c` usa las estadísticas de FreeRTOS (`uxTaskGetSystemState`, contador de 64 bits con `esp_timer`). Calcula `carga = 100 − tiempo de la tarea idle de ese núcleo / tiempo transcurrido`. Se publica en el latido como `carga_n0`, `carga_n1` y `cpu_tareas`.

---

## 4. Requisitos del curso (R1–R10): dónde se cumple cada uno

| Req. | Cómo se cumple | Dónde |
|---|---|---|
| R1 | Varias tareas concurrentes con prioridades y núcleos asignados | `main.c` (sección 3) |
| R2 | Muestreo periódico con **GPTimer** (alarma → notificación a la tarea) | `main.c` (`temporizador_iniciar`) |
| R3 | **Interrupción** del pluviómetro → semáforo → tarea con antirrebote | `sensores.c` |
| R4 | **Colas** entre productores y consumidores, con contadores de pérdidas | `main.c` (`cola`, `cola_nube`), `almacen.c` (`cola_sd`) |
| R5 | **Mutex** en los recursos compartidos (configuración, tablero, microSD, modelo de IA) | `main.c`, `web.c`, `almacen.c`, `modelo_ia.c` |
| R6 | **Grupo de eventos** `BIT_CONECTADO` (estado de la red) | `nube.c` |
| R7 | Manejadores de eventos de WiFi y MQTT | `nube.c` |
| R8 | Configuración remota **validada** (periodo 2 s–10 min, versión), reenviada por LoRa | `main.c` (`cfg_aplicar`), `trama.c` |
| R9 | **Latido** con heap, pila mínima de cada tarea y carga de cada núcleo | `main.c` (`publicar_latido`), `monitor.c` |
| R10 | Indicador local: LED de estado | `indicador.c` |

**Complejidad adicional:**
- red neuronal en el borde con WCET medido;
- **re-entrenamiento en el propio microcontrolador**;
- uso de ambos núcleos con la carga de cada uno medida;
- protocolo de trama propio con CRC-16;
- almacenamiento y reenvío en microSD;
- contador de pulsos por hardware (PCNT).

---

## 5. Datos: Tumaco y simulación en Wokwi

### 5.1 Datos reales de Tumaco
- **Fuente:** Open-Meteo, reanálisis ERA5. Datos públicos, por hora, de 2022 a 2024 (26 304 horas, sin huecos). Coordenadas lat 1,81, lon −78,76.
- **Archivo:** `ia/datos_tumaco_2022_2024.csv` en el proyecto `Iot_jhonbrandol_Proyecto_final`.
- **Variables:** temperatura del aire, humedad relativa, temperatura del suelo (0–7 cm), luz y lluvia. La luz es radiación solar × 120 lx por W/m².
- **Clima de Tumaco:**
  - temperatura promedio 25,7 °C (21–31,6);
  - humedad promedio 87 %;
  - suelo promedio 26,4 °C;
  - lluvia de 3 200 a 4 800 mm por año.
- **Limitación:** la celda del reanálisis está en la costa (0 m) y puede suavizar los extremos respecto a una estación en tierra. Es otra razón para que el ESP32 se re-entrene con sus propias mediciones.

### 5.2 Por qué hubo que cambiar de Cali a Tumaco
El primer modelo se había entrenado con datos de Cali. Probado sobre datos **normales** de Tumaco, marcaba como anomalía el **42 %** de las horas. Al revés, el modelo de Tumaco probado en Cali marca el **88 %**.

**Conclusión para el informe:** un modelo de IA entrenado en un sitio no se puede llevar a otro sin re-entrenarlo. Por eso el coordinador se re-entrena solo (sección 7).

### 5.3 Simulación en Wokwi (`DATOS_SIMULADOS=1`)
En Wokwi los sensores tienen valores fijos. Para que las gráficas se muevan solas, cada estación **reproduce 14 días reales de Tumaco**: las dos semanas de 2024 con más lluvia, del 8 al 21 de enero, con 220 mm y 180 horas de lluvia.

- **Reloj acelerado:** 1 segundo real = 1 hora de datos. Un día pasa en 24 s y los 14 días en 5,6 min. Se usa la hora de internet (SNTP), así que todas las estaciones muestran la misma hora.
- **Muestreo cada 2 s en simulación:** es el mínimo del DHT22. Cada punto de la gráfica avanza 2 horas. En campo el periodo es de 10 s o más.
- **Cada estación con su microclima:** la estación 2 es +0,5 °C y −2 % de humedad; la estación 3 es −1,5 °C y +4 %; la estación 4, bajo la sombra del cacao, es −0,7 °C y +2 %. La lluvia de cada una se multiplica por 0,8 a 1,2. Con estos microclimas la IA da entre 7 y 11 falsas alarmas en 336 horas por estación (un desplazamiento de +1 °C daba 34, por eso no se usó).
- **Gases (MQ-2):** curva con picos a las 7 y a las 18 h. No hay dato público equivalente.
- **Los sensores se siguen leyendo de verdad**, con los mismos tiempos. Si se desconecta uno en Wokwi, sigue saliendo `null`. El botón del pluviómetro sigue sumando volteos por interrupción.
- **Fallas a propósito:** cada 40 muestras se inyecta una falla para ver a la IA marcar la anomalía (sensor al sol +14 °C, humedad 10 % o suelo a 60 °C). El monitor serie la anuncia con `FALLA SIMULADA`.
- **Archivos:** la tabla está en `src/escenario.h` (la genera `ia/escenario.py`), el código en `src/sensores.c` (`escenario_aplicar`) y los parámetros en `src/config.h`.
- **En la placa física con sensores reales:** compilar con `-DDATOS_SIMULADOS=0`.

---

## 6. La IA: autoencoder detector de anomalías

### 6.1 Idea
Un **autoencoder** es una red que aprende a "copiar" su entrada pasando por un cuello de botella. Solo se entrena con datos normales:

- si la medición es normal, la reconstruye bien (error bajo);
- si es rara, la reconstruye mal (error alto).

El **puntaje** es ese error. Si supera un **umbral**, la medición es anomalía.

- **Entradas (4):** temperatura del aire, humedad, temperatura del suelo y luz, normalizadas con la media y la desviación del entrenamiento.
- **Red:** 4 → 8 → 2 → 8 → 4, con tanh en las capas ocultas y salida lineal: **118 parámetros**.
- **Un sensor sin respuesta** (`null`) es anomalía por regla, sin pasar por la red.

### 6.2 Cómo se entrenó el modelo de fábrica (en el PC)
Script: `ia/entrenar.py` del proyecto `Iot_jhonbrandol_Proyecto_final`. Solo necesita numpy.

1. Descarga o lee las horas de Tumaco.
2. **Entrena con 2022–2023** (17 520 horas) y **prueba con 2024** (8 784 horas que no vio).
3. Usa retropropagación con el optimizador Adam: 300 épocas, lotes de 256, tasa de aprendizaje 0,003.
4. **Umbral** = percentil 99,5 del error en entrenamiento = **0,2885**.
5. Exporta los pesos a C (`src/modelo_ia_pesos.h`) y a JSON (`coordinador/modelo_ia.json`), y escribe `ia/resultados_entrenamiento.md`.

**Resultados (2024, datos no vistos):**

| Prueba | Resultado |
|---|---|
| Falsas alarmas sobre datos reales normales | **2,33 %** |
| Temperatura del aire con salto de +12 a +25 °C | 100 % detectadas |
| Temperatura bajo cero o casi | 100 % |
| Humedad pegada en 0–15 % | 100 % |
| Suelo de 55 a 100 °C | 100 % |
| Luz excesiva (LDR expuesto) | 77,8 % |
| Valores de prueba de Wokwi (80 °C, 100 %) | 100 % |

**Verificación cruzada:** la inferencia en C da el mismo puntaje que la versión en Python (0,6412 para 24 °C, 80 %, suelo 23 °C, 905 lx).

### 6.3 Inferencia en el ESP32
- Archivo: `src/modelo_ia.c`, en C puro, sin TensorFlow Lite (para 118 pesos no hace falta).
- Corre en la tarea `ia` (núcleo 1) para **cada medición** de las cuatro estaciones.
- Se mide con `esp_timer` y se publica en cada medición (`ia_us`) y en el latido (`ia_us_prom`, `ia_us_max`).
- En SystemView es el **evento de usuario 1**.
- El modelo activo está en RAM protegido por un mutex, porque el re-entrenamiento lo puede cambiar.

### 6.4 Diagnóstico: qué sensor revisar (panel web)
La IA no corrige datos: **revisa cada medición y la marca** si no es confiable. Sirve para avisar el mantenimiento de las estaciones, y más adelante para que el modelo de moniliasis no use datos de un sensor dañado.

- **Sensor sospechoso.** Además del puntaje total, `ia_evaluar` calcula el error de reconstrucción de **cada variable**. La que el modelo peor reconstruye es la sospechosa (`ia_causa`). Su aporte en porcentaje se muestra en el panel.
  - Si un sensor no responde, la causa es directa: DHT22 o DS18B20 sin respuesta.
- **Verificación con 2024 (datos no vistos)**, inyectando fallas:

  | Falla inyectada | Causa bien identificada |
  |---|---|
  | temperatura del aire | 100 % |
  | humedad | 100 % |
  | temperatura del suelo | 100 % |
  | luz | **48 %**: una luz anómala también deforma la reconstrucción de las otras variables; por eso el panel muestra el aporte de las cuatro |

- **El panel** (`src/web/index.html`, sección "Diagnóstico de sensores") revisa las últimas 15 mediciones de cada estación:

  | Anomalías en las últimas 15 | Estado |
  |---|---|
  | 0 | **sensores OK** |
  | 1 a 3 | **vigilar**: puede ser un evento real (aguacero, ráfaga) o el inicio de una falla |
  | 4 o más | **revisar sensor**: falla probable |

  Para cada estación con anomalías muestra:
  - el sensor sospechoso;
  - el aporte de cada variable;
  - las posibles causas y **qué hacer** (recomendaciones para técnicos de campo en Tumaco: abrigo meteorológico, salitre, sonda desenterrada, conector mojado…).

  En las gráficas, los puntos anómalos salen en rojo, y más grandes en la variable sospechosa.
- **Tarjeta del modelo de IA:** versión del modelo, umbral, resultado del último re-entrenamiento y botón **Re-entrenar ahora**.
- **Datos que lo alimentan:**
  - `/api/datos`: cada punto del historial trae `anomalia`, `causa` y `puntaje`, y cada estación trae `diag` con la última anomalía y los aportes;
  - las mediciones MQTT llevan `ia_causa`.

---

## 7. Re-entrenamiento dentro del ESP32

**Archivos:** `src/reentreno.c` y `src/reentreno.h`. La matemática del entrenamiento está en `src/modelo_ia.c` (`ia_entrenar_epoca`).

### 7.1 Cómo funciona (tarea `reentreno`, núcleo 1, prioridad 1)
1. **Lee los datos de la microSD** (`/sd/datos.csv`). Toma hasta 2 000 mediciones al azar con muestreo de reservorio, así que la memoria no crece aunque el archivo sea enorme.
   - **No aprende de filas marcadas como anomalía ni con sensores sin dato**, para no "aprender las fallas".
   - Si no hay microSD, usa las últimas 600 mediciones normales guardadas en RAM.
2. **Aparta el 20 % para validar** y re-entrena el 80 %. Parte del modelo actual (ajuste fino) y conserva la normalización de fábrica. Usa Adam con 30 épocas, lotes de 32 y tasa 0,001.
3. **Umbral nuevo** = percentil 99,5 del error, acotado entre 0,5 y 2 veces el de fábrica.
4. **Solo adopta el modelo nuevo si es mejor:** en la validación no puede dar más falsas alarmas que el actual y debe seguir detectando al menos el 95 % de las fallas inyectadas. Si no cumple, se queda con el actual.
5. **Si lo adopta, lo guarda** en `/sd/modelo_ia.bin` con CRC-32 y lo carga al arrancar. Para volver al modelo de fábrica basta borrar ese archivo.
6. **Mide los tiempos** de lectura de la microSD y de entrenamiento, y publica el resultado (mensaje `"tipo":"reentreno"`).

**Cuándo se ejecuta:**
- **En la simulación:** a los 3 minutos de arrancar y luego cada 10 minutos.
- **En campo:** a las 24 horas y luego cada 7 días.
- **Manualmente (exposición):** abriendo `http://localhost:8180/api/reentreno?ya=1`. Sin `?ya=1`, esa dirección muestra el resultado del último entrenamiento.

### 7.2 Prueba del algoritmo en el PC (mismo código C)
`pruebas/prueba_reentreno.c` compila `modelo_ia.c` y `reentreno.c` con `gcc`, sin FreeRTOS, y los entrena con 2 000 horas reales.

```powershell
cd pruebas
gcc -O2 -DPRUEBA_PC -DREENTRENO_EPOCAS=30 -I../src prueba_reentreno.c ../src/modelo_ia.c ../src/reentreno.c -lm -o prueba_reentreno.exe
.\prueba_reentreno.exe ..\..\Iot_jhonbrandol_Proyecto_final\ia\datos_tumaco_2022_2024.csv 2024
```

| Caso | Falsas alarmas antes → después | Fallas detectadas | Decisión |
|---|---|---|---|
| Tumaco 2024 (mismo sitio, año nuevo) | 0,75 % → 0,00 % | 100 % | adopta |
| Cali 2024 (otro sitio: caso extremo) | **87,75 % → 1,50 %** | 100 % | adopta |

En el PC tarda unos 45 ms (≈ 1 µs por muestra y época). **En el ESP32 está por medir:** campos `entreno_ms` y `us_por_muestra` del mensaje `reentreno`, y la marca 2 en SystemView.

### 7.3 Cuánto gasta (estimación; se confirma con las mediciones)

| Recurso | Inferencia | Re-entrenamiento |
|---|---|---|
| Flash | 472 B de pesos más el código | código de entrenamiento (unos KB) |
| RAM fija | modelo activo ≈ 0,5 KB | optimizador Adam ≈ 1,3 KB, respaldo RAM 9,6 KB |
| RAM temporal | 64 B de pila | hasta 32 KB de datos y 6,4 KB de puntajes, **solo mientras entrena** |
| Cálculo | ~120 multiplicaciones-suma y 18 tanh por medición | 1 600 muestras × 30 épocas ≈ 48 000 pasadas adelante-atrás |
| Tiempo | decenas de µs (**medir**: `ia_us_prom`) | segundos (**medir**: `entreno_ms`) |
| Frecuencia | cada medición | una vez por semana en campo |
| Energía | ≈ 0,5 W × 40 µs ≈ 20 µJ por inferencia (estimado) | ≈ 0,5 W × t_entreno (estimado; **medir con el medidor USB**) |

**Prioridad baja:** el re-entrenamiento no retrasa el muestreo ni la IA. Las tareas de prioridad 3–5 del núcleo 1 lo interrumpen. Entre épocas cede la CPU para que corra la tarea idle.

---

## 8. Almacenamiento en microSD y cálculo de llenado

- **Archivo `src/almacen.c`.** La tarea `sd` es la única que escribe en la tarjeta: abre, escribe y cierra en cada línea, así un corte de energía pierde como mucho una línea.
- **`/sd/datos.csv`:** **todas** las mediciones, haya red o no. Columnas: `fecha, uptime_s, est, via, seq, temp, hum, temp_suelo, luz_lux, aire, lluvia_mm, viento_kmh, rssi, anomalia, ia_puntaje, ia_us, lat_us`.
- **`/sd/pend.txt`:** mensajes que no se pudieron publicar por falta de red. Se reenvían en lotes de 10 cuando vuelve la conexión y luego se borra el archivo.
- **`/sd/modelo_ia.bin`:** último modelo re-entrenado adoptado.

**Cálculo del tiempo de llenado (experimento):**
1. Correr el sistema un tiempo conocido (por ejemplo 1 hora).
2. Leer en el latido `sd_bytes_dia` (bytes por día al ritmo actual) y `sd_dias` (días que alcanza el espacio libre).
3. Fórmulas:
   ```
   bytes por día   = estaciones × (86 400 / periodo_s) × bytes por registro   (≈ 90 B por registro)
   días de llenado = espacio libre / bytes por día
   ```

| Periodo | Por día (4 estaciones) | En 7 meses (213 días) |
|---|---|---|
| 60 s | 0,52 MB | 111 MB |
| 10 s | 3,1 MB | 663 MB |
| 2 s (simulación) | 15,6 MB | 3,3 GB |

Con la simulación acelerada se mide con el periodo de 2 s. Para el periodo de campo se escala: a 10 s es 5 veces menos.

---

## 9. Protocolo de trama LoRa y configuración remota

- **Trama de datos** (estación → coordinador) y **trama de configuración** (coordinador → estación): binarias y empaquetadas, con byte mágico `0xA5`, versión y **CRC-16** (`src/trama.c`, `src/trama.h`). Ocupan como máximo 32 bytes.
- **El coordinador detecta:**
  - tramas perdidas, por los huecos en el número de secuencia;
  - estaciones caídas, por 3 periodos sin noticias (`sin_senal`).
- **Bajada de configuración:**
  1. Desde el panel se publica en `lab/jhonbrandol/config`.
  2. El coordinador la valida y la reenvía.
  3. Cada estación escucha 1 s después de transmitir (1,5 s en la placa física), como LoRaWAN clase A.

**Temas MQTT:** `lab/jhonbrandol/telemetria` (mediciones, latido, re-entreno), `/estado` (última voluntad), `/config`, `/lora_sim`.

---

## 10. Cómo compilar, simular y medir

### 10.1 Compilar
En VS Code con PlatformIO, **Build** compila las cuatro estaciones de Wokwi (`estacion1_gateway`, `estacion2`, `estacion3`, `estacion4`). Cada una deja `.pio/build/<entorno>/wokwi.bin`: bootloader + particiones + programa, armado por `tools/pio_wokwi.py`.

**Importante:** no compilar dos veces al mismo tiempo ni hacer Clean mientras compila, porque se dañan las carpetas de compilación.

### 10.2 Simular las cuatro estaciones
1. **Coordinador:** en la carpeta del proyecto, **F1 → Wokwi: Start Simulator**.
2. **Estación 2:** **Archivo → Nueva ventana**, abrir `wokwi\estacion2`, y **F1 → Wokwi: Start Simulator**.
3. **Estación 3:** lo mismo con `wokwi\estacion3`.
4. **Estación 4:** lo mismo con `wokwi\estacion4`.
5. Mantener las cuatro ventanas visibles (Wokwi pausa la que queda oculta).
6. **Tablero:** `http://localhost:8180`. **Re-entreno:** `http://localhost:8180/api/reentreno`.

### 10.3 Medir con SEGGER SystemView (coordinador y una estación remota)
Se graban **dos trazas**: una del **coordinador** y otra de la **estación 2**. La estación 2 representa a las 2, 3 y 4, que llevan el mismo firmware.

| | Coordinador | Estación remota |
|---|---|---|
| Entorno PlatformIO | `estacion1_traza` | `estacion2_traza` |
| Carpeta de Wokwi | `wokwi/traza` | `wokwi/traza_e2` |
| Puerto de la traza | `localhost:4000` | `localhost:4001` |
| Reemplaza a | `estacion1_gateway` (carpeta del proyecto) | `estacion2` (carpeta `wokwi/estacion2`) |

Los entornos de traza usan `sdkconfig.traza`: un solo núcleo, traza activa y consola apagada (los `printf` salen como mensajes en SystemView).

**Pasos:**
1. **Compilar** los dos entornos: en PlatformIO elegir `estacion1_traza` y Build, luego `estacion2_traza` y Build.
2. **Iniciar las simulaciones**, cada una en su ventana de VS Code (F1 → Wokwi: Start Simulator):
   - `wokwi/traza` (coordinador con traza);
   - `wokwi/traza_e2` (estación 2 con traza);
   - `wokwi/estacion3` y `wokwi/estacion4` (normales), para que el coordinador tenga tráfico de las demás.

   No abrir a la vez la versión normal y la de traza de la misma estación: comparten el cliente MQTT.
3. **Esperar unos 30 s** a que se conecten. Después grabar en una terminal, desde la carpeta del proyecto:
   ```powershell
   python tools/capturar_systemview.py 10
   python tools/capturar_systemview.py 10 rfc2217://localhost:4001 estacion2
   ```
   También desde PlatformIO: Project Tasks → (entorno) → Custom → **Capturar traza SystemView**. Quedan `trazas/traza_coordinador_<fecha>.svdat` y `trazas/traza_estacion2_<fecha>.svdat`.
4. **Durante la grabación,** presionar el **botón del pluviómetro** para medir la latencia de la interrupción. En el coordinador se puede pedir un re-entrenamiento con `http://localhost:8180/api/reentreno?ya=1`: la traza del coordinador también sirve el panel en el 8180.
5. **Abrir cada `.svdat`** en SystemView (File → Load Data) y medir:

| Qué medir | Dónde en SystemView | Coordinador | Estación |
|---|---|---|---|
| Periodo de muestreo (y su variación, *jitter*) | tiempo entre activaciones de la tarea `muestreo` | ✔ | ✔ |
| Latencia ISR → tarea | desde la interrupción del GPIO 27 hasta que corre `pluvio` | ✔ | ✔ |
| Duración de la lectura de sensores | evento de usuario **3** | ✔ | ✔ |
| Duración de la transmisión LoRa | evento de usuario **4** | — | ✔ |
| WCET de la inferencia de la IA | evento de usuario **1** (mínimo, promedio, máximo) | ✔ | — |
| Duración del re-entrenamiento | evento de usuario **2** | ✔ | — |
| Carga de CPU por tarea | vista *CPU Load* / *Runtime* | ✔ | ✔ |
| Mensajes del firmware | ventana *Terminal* / *Log* | ✔ | ✔ |

**Comparación para el informe:** la estación remota es mucho más liviana (mide, transmite y duerme), y el coordinador concentra red, IA, microSD y web. Las dos trazas lo muestran con números: carga de CPU y tiempo de cada actividad.

6. **Placa física:** entorno `estacion1_fisico_traza` y `python tools/capturar_systemview.py 10 COMx`.

**Memoria en la traza.** Cada 5 s el firmware de traza envía mensajes cortos (ventana *Terminal*, o *Show only Messages* con Ctrl+Shift+M):
- `mem: heap=… min=… total=…`: heap libre ahora, el mínimo desde el arranque y el total, en bytes;
- `pila: muestreo=… ia=… …`: la pila que **nunca** ha usado cada tarea, en bytes. Si un valor baja de ~300 B, esa pila está justa.

Completan la columna *Stack Information* de la pestaña *Context* y los datos de compilación de la sección 2 (RAM y Flash estáticas).

**Cuánto grabar.** El puerto serie de Wokwi tiene un ancho de banda limitado (en la Práctica 4, 10 s dieron unos 3 200 eventos). El coordinador genera muchos más eventos por WiFi, MQTT y la web.

| Grabación | Duración | Por qué |
|---|---|---|
| Estación 2 | **20 s** | 10 muestras (una cada 2 s), 10 transmisiones LoRa, 4 mensajes de memoria |
| Coordinador, normal | **10 s** primero; si no hay eventos *Overflow*, **20 s** | 5 muestras propias, más las tramas de 3 estaciones, la IA y el latido |
| Coordinador, re-entrenamiento | **30 s**, pidiendo `/api/reentreno?ya=1` justo después de iniciar | El re-entreno dura unos segundos; con 30 s queda completo dentro |

Si en la lista aparecen eventos **Overflow**, se perdieron eventos: grabar menos tiempo.

**Capturas para el informe** (una por ítem, como en la Práctica 4):
1. *System Information* y barra de estado (eventos y duración), de cada traza.
2. *Context* ordenada por *CPU Load*, del coordinador y de la estación. Es la comparación principal.
3. *Timeline* de unos 2 s en la estación: muestreo → lectura (marca 3) → LoRa (marca 4) → Idle.
4. *Timeline* del coordinador con una trama recibida: `rx_lora` → `ia` (marca 1) → `nube`.
5. *Events List* con la ISR del pluviómetro y el `TaskRun` de `pluvio` (latencia).
6. *Show only Messages* con las líneas `mem:` y `pila:`.
7. *Timeline* del re-entrenamiento (marca 2) mientras las demás tareas siguen corriendo.

Advertencia de la Práctica 4: *Total Blocked Time* no sirve para tareas que duermen; hay que verificar con *runs after* y la línea de tiempo.

### 10.4 Consumo de energía (medidor USB)
Medir corriente y voltaje en la entrada USB de la placa física, en estas condiciones:

| Condición | Corriente (mA) | Potencia (W) |
|---|---|---|
| reposo con WiFi conectado | por medir | |
| muestreo e IA normales | por medir | |
| durante el re-entrenamiento | por medir | |
| sin WiFi (guardando en microSD) | por medir | |

Energía de una operación = potencia × duración (la duración sale de SystemView o del latido).

---

## 11. Experimentos (mínimo 3)

| # | Experimento | Cómo hacerlo | Qué medir (evidencia) |
|---|---|---|---|
| 1 | **Caída de la red** | Desconectar el WiFi del coordinador (o el broker) unos minutos y volver a conectar | `diferidos`, `sd_pend`, `sd_reenv` del latido; que no se pierda ninguna medición (secuencias completas) |
| 2 | **Configuración inválida** | Publicar en `/config` un periodo fuera de rango (por ejemplo 100 ms o 1 hora) | Que se acote a 2 s–10 min, cambie la versión y llegue por LoRa a las estaciones |
| 3 | **Sensor desconectado / fallas** | En Wokwi, quitar el cable del DHT22; además, observar las `FALLA SIMULADA` | `null` en la medición, `anomalia:true`, puntaje de la IA |
| 4 (extra) | **Re-entrenamiento** | `/api/reentreno?ya=1` o esperar el automático | `entreno_ms`, falsas alarmas antes y después, detección, `adoptado` |
| 5 (extra) | **Llenado de la microSD** | Correr 1 hora | `sd_bytes_dia`, `sd_dias` y proyección a 7 meses |

---

## 12. Archivos del proyecto

### Proyecto ESP32: `Iot_jhonbrandol_ProyectoFinal_ESP32`

| Archivo | Para qué |
|---|---|
| `platformio.ini` | Entornos: 4 estaciones de Wokwi, traza, placa física |
| `particiones.csv`, `sdkconfig.defaults` | Flash de 4 MB, programa de 3 MB, estadísticas de FreeRTOS |
| `sdkconfig.traza` | Configuración para SystemView |
| `diagram.json`, `wokwi.toml`, `wokwi/*` | Circuitos y configuración de Wokwi |
| `src/config.h` | **Todos los parámetros**: pines, periodos, núcleos, simulación, re-entreno |
| `src/main.c` | Tareas, colas, configuración, publicación, latido |
| `src/sensores.c/.h` | DHT22, DS18B20, ADC, pluviómetro (ISR) y escenario simulado |
| `src/escenario.h` | 14 días reales de Tumaco (generado) |
| `src/anemometro.c/.h` | Anemómetro con PCNT y generador de viento simulado |
| `src/modelo_ia.c/.h` | Inferencia y entrenamiento del autoencoder |
| `src/modelo_ia_pesos.h` | Pesos de fábrica (generado por `ia/entrenar.py`) |
| `src/reentreno.c/.h` | Re-entrenamiento en el ESP32 |
| `src/almacen.c/.h` | microSD: registro, pendientes, estado |
| `src/monitor.c/.h` | Pila de cada tarea y carga de cada núcleo |
| `src/nube.c/.h` | WiFi, MQTT, SNTP, grupo de eventos |
| `src/web.c`, `src/web/index.html` | Tablero web y `/api/datos`, `/api/reentreno` |
| `src/trama.c/.h` | Trama binaria con CRC-16 |
| `src/radio_sim.c`, `src/radio_sx1276.c`, `src/radio.h` | LoRa simulado por MQTT y LoRa real |
| `src/indicador.c/.h` | LED de estado |
| `src/traza.c` | Control de la traza de SystemView |
| `src/wifi_local.ejemplo.h` | Plantilla para la red WiFi de la placa física (el real, `wifi_local.h`, no se publica) |
| `tools/pio_wokwi.py` | Arma `wokwi.bin` |
| `tools/pio_systemview.py`, `tools/capturar_systemview.py` | Compilar y grabar la traza |
| `pruebas/prueba_reentreno.c` | Prueba en el PC del re-entrenamiento |
| `tablero/tablero.py` | Tablero de escritorio (PC) |

### Proyecto de apoyo: `Iot_jhonbrandol_Proyecto_final` (carpeta `ia/`)

| Archivo | Para qué |
|---|---|
| `ia/entrenar.py` | Entrena el modelo de fábrica con Tumaco y exporta los pesos |
| `ia/escenario.py` | Genera `src/escenario.h` (simulación de Wokwi) |
| `ia/datos_tumaco_2022_2024.csv` | Datos reales de Tumaco |
| `ia/datos_cali_2022_2024.csv` | Datos de Cali (solo para la comparación entre sitios) |
| `ia/resultados_entrenamiento.md` | Resultados del entrenamiento (tabla para el informe) |

---

## 13. Historia de decisiones (para la sección de diseño del informe)

1. **Coordinador ESP32.** Se evaluó una Raspberry Pi 5 como coordinador, pero se eligió el ESP32 para la asignatura: es el sistema embebido del curso y se pueden medir tiempos reales.
2. **Flash de 4 MB.** Con IA, microSD y web el programa no cabía en la partición de 1 MB; se pasó a 3 MB.
3. **Dos núcleos.** La red va en el núcleo 0 y la adquisición e IA en el 1. La carga de cada uno se mide.
4. **Pantalla OLED descartada.** Todo se ve en el celular (tablero web) y queda el LED como indicador local (R10).
5. **microSD con almacenamiento y reenvío.** Así no se pierden datos sin red, y la tarjeta permite medir el llenado.
6. **Anemómetro con PCNT.** Cuenta pulsos sin una interrupción por pulso.
7. **IA en C puro.** Para 118 pesos no se justifica TensorFlow Lite.
8. **Sitio Tumaco.** El modelo de Cali no servía (42 % de falsas alarmas); se re-entrenó con Tumaco (2,3 %).
9. **Re-entrenamiento en el borde.** Cada sitio y cada estación se adapta sola, con salvaguardas (validación, umbral acotado y posibilidad de volver al modelo de fábrica).
10. **Simulación con datos reales acelerados.** Las gráficas se mueven solas con clima real de Tumaco (1 s = 1 h).
11. **Cuarta estación.** Se agregó para cubrir una parcela bajo la sombra del cacao, con 4 nodos como el diseño del trabajo de grado. Solo hizo falta subir `NUM_ESTACIONES`, crear el entorno `estacion4` y su carpeta de Wokwi. El coordinador, la IA y el panel ya funcionaban para N estaciones.
12. **Panel de diagnóstico.** La IA indica el sensor sospechoso y el panel da posibles causas y recomendaciones para el técnico de campo.

---

## 14. Pendientes

- [ ] Correr las cuatro estaciones en Wokwi y confirmar que funcionan la microSD, el anemómetro, SNTP y el re-entreno.
- [ ] Grabar la traza de SystemView (periodo, latencia ISR → tarea, WCET de la IA, re-entreno).
- [ ] Hacer los 3 experimentos y guardar capturas y latidos.
- [ ] Medir el consumo con el medidor USB en la placa física.
- [x] Mostrar en el tablero la anomalía, el sensor sospechoso, las recomendaciones y el re-entreno.
- [ ] Mostrar en el tablero el viento y el estado de la microSD.
- [ ] Modelo de riesgo de moniliasis del cacao (siguiente etapa; trabajo de grado).
- [ ] Propuesta (miércoles 16), informe (máximo 10 páginas), video de 3–5 min, presentación (sábado 19).
