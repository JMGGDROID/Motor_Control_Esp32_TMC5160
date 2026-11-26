# MotorPAP · ESP32-S3 y TMC5160

Firmware para controlar un motor paso a paso bipolar de un solo eje desde un panel web alojado en el ESP32-S3. El ESP32 configura y diagnostica el TMC5160 por SPI y genera los pulsos de movimiento mediante STEP/DIR.

## Funciones

- Control manual en ambos sentidos, parada y posicionamiento por pasos o milímetros.
- Ajuste de velocidad, aceleración, deceleración, corriente y micropasos desde el panel.
- Calibración del eje y ajuste de la referencia de origen.
- Editor de código G con carga y guardado de archivos, ejecución de programas y envío de comandos individuales.
- Gráfica de telemetría, diagnóstico del driver y registro de eventos.
- Configuración Wi-Fi en modo cliente o punto de acceso.

## Hardware y cableado

El montaje utiliza una **YD-ESP32-S3**, un **BigTreeTech TMC5160T Pro V1.0**, un motor paso a paso bipolar y una fuente de potencia adecuada para el driver y el motor.

<img src="imagenes/714cx5on48L._AC_UF1000,1000_QL80_.jpg" alt="Placa de desarrollo ESP32-S3 con dos puertos USB-C" width="260">
<img src="imagenes/TMC5160.png" alt="Driver BigTreeTech TMC5160T Pro V1.0 con disipador rojo" width="260">

| YD-ESP32-S3 | TMC5160T Pro V1.0 | Función |
| --- | --- | --- |
| GPIO 4 | EN (J1.1) | Habilitación activa en bajo |
| GPIO 5 | STEP (J1.7) | Pulsos de paso |
| GPIO 6 | DIR (J1.8) | Dirección |
| GPIO 10 | CSN (J1.4) | Selección SPI |
| GPIO 11 | SDI (J1.2) | MOSI |
| GPIO 12 | SDO (J1.5) | MISO |
| GPIO 13 | SCK (J1.3) | Reloj SPI |
| 3.3 V | VIO (J2.7) | Alimentación lógica |
| GND | GND (J2.8) | Masa común |

Conecta la fuente de potencia a **VM (J2.1)** y **GND (J2.2)**. Conecta una bobina del motor a **A1/A2** y la otra a **B1/B2**. Identifica los terminales con el [pinout oficial de BigTreeTech](https://global.bttwiki.com/TMC5160T%20Pro%20V1.0.html#pin-description).

Para mantener el driver deshabilitado mientras el ESP32 se reinicia, conecta una resistencia de **10 kΩ entre EN y VIO (3,3 V)**. Mantén el cable directo entre GPIO 4 y EN. Haz el cableado con las fuentes apagadas y deja **VM apagada durante la carga del firmware**.

En **Motor → Estado del TMC5160** se muestran los avisos equivalentes a DIAG0 y DIAG1 por SPI. DIAG0 refleja fallos, temperatura y reinicio. DIAG1 muestra el indicador de bloqueo cuando StallGuard está activo en SpreadCycle y hay velocidad suficiente. Una consulta periódica puede pasar por alto avisos breves. [Ficha técnica del TMC5160, sección 6.5.5](https://www.analog.com/media/en/technical-documentation/data-sheets/tmc5160a_datasheet_rev1.18.pdf#page=56)

### LED RGB integrado

| Estado | LED (GPIO 48) |
| --- | --- |
| Driver deshabilitado | Rojo fijo |
| Driver habilitado y motor parado | Verde fijo |
| Motor en movimiento | Azul intermitente |

## Compilar y cargar

1. Abre la carpeta del proyecto en PlatformIO. El entorno de [platformio.ini](platformio.ini) usa **ESP-IDF 5.2.1** y tiene como destino `esp32-s3-devkitc-1`.
2. Conecta la placa por USB. Ajusta `upload_port` y `monitor_port` al puerto de tu equipo. El proyecto usa `COM8`. La configuración del proyecto reserva 16 MiB de flash y habilita PSRAM octal. PlatformIO puede mostrar las especificaciones de la placa genérica de su catálogo durante la compilación. El firmware imprime la flash y PSRAM detectadas al arrancar. Usa una placa con 16 MiB de flash y PSRAM octal compatible con esta configuración.
3. Ejecuta estos comandos desde la raíz del proyecto con la fuente del motor apagada.

```sh
pio run
pio run -t upload
pio device monitor
```

La carga está configurada a **460800 baudios**. Si falla la transferencia con algún cable o adaptador, prueba con `upload_speed = 230400` en `platformio.ini`.

El menú serie usa **UART0 a 115200 baudios**. Conecta el USB del puente USB–UART de la placa para enviar comandos al menú. En el primer arranque, el monitor serie muestra las redes Wi-Fi de 2,4 GHz disponibles. Selecciona una red e introduce su clave. Envía `R` para volver a buscar o cambiar de red. Abre en el navegador la dirección HTTP que muestra el monitor serie.

## Uso del panel

1. Abre la URL indicada en el monitor serie. El ESP32 sirve el panel por HTTP en el puerto 80.
2. Selecciona una plantilla de motor o revisa los pasos completos por vuelta y el límite de corriente. Configura la corriente en A RMS y los micropasos con el driver deshabilitado.
3. Habilita el driver y comprueba el sentido con un movimiento manual (Jog). Ajusta la velocidad y las rampas del eje desde el panel.
4. Para usar milímetros, calibra los pulsos STEP por milímetro o los milímetros por vuelta. Puedes guardar la posición actual como referencia para el botón de retorno. Las coordenadas absolutas de código G se calculan desde el cero del contador de posición.

La posición y la velocidad se estiman a partir de los pulsos STEP que emite el ESP32. El firmware no mide la posición física con un encoder ni busca un final de carrera. En el control manual, la parada normal frena con la rampa y mantiene la corriente de sujeción. Deshabilitar el driver corta los pulsos y la salida. El navegador renueva la autorización durante el movimiento. Si el plazo de 3 s vence, se deshabilita la salida.

La gráfica muestra muestras recientes de posición, velocidad y corriente. Las corrientes de bobina son estimaciones calculadas con los registros del driver. El registro conserva hasta 48 eventos en RAM y se reinicia al apagar o reiniciar el ESP32.

### Red y persistencia

| Configuración | Comportamiento |
| --- | --- |
| Wi-Fi cliente (STA) | Se conecta a una red de 2,4 GHz. Usa DHCP o la IP manual del panel. |
| Punto de acceso (AP) | Crea una red WPA2. El modo automático usa 192.168.4.1/24 y asigna IP por DHCP. Con IP manual, configura también la IP del dispositivo cliente en la misma subred. |
| Credenciales e IPv4 | Se guardan en NVS. Si falla un cambio iniciado desde el panel, el firmware intenta recuperar la configuración anterior. |
| Plantillas de motor | La biblioteca se guarda en el navegador. El ESP32 guarda en NVS el perfil aplicado desde el panel. |

Si cambia la dirección IP al aplicar un ajuste de red, abre la nueva dirección. Desde UART0 puedes enviar R para volver a escanear y seleccionar una red. Abrir el menú serie deshabilita el motor.

## Modos de funcionamiento del TMC5160

El TMC5160 puede regular la corriente de las bobinas de dos formas. El ESP32 utiliza las mismas señales STEP/DIR en ambos modos.

| Modo | Funcionamiento | Cuándo se usa |
| --- | --- | --- |
| **StealthChop** | Ajusta automáticamente la tensión aplicada a las bobinas mediante PWM para aproximarse a la corriente configurada. | Reduce el ruido a baja velocidad. Al subir las rpm, puede disminuir el par disponible. |
| **SpreadCycle** | Mide la corriente de las bobinas y conmuta la etapa de potencia para mantenerla cerca del objetivo de cada micropaso. | Suele ofrecer mayor estabilidad al acelerar, al aumentar las rpm o cuando cambia la carga. Puede generar más ruido audible. |

El modo seleccionado se mantiene en todo el rango de velocidad. Con **Modo silencioso en ON**, el driver usa StealthChop. Con el selector en **OFF**, usa SpreadCycle. Cambia el modo con el driver deshabilitado. [Ficha técnica del TMC5160, secciones 7.5 y 8](https://www.analog.com/media/en/technical-documentation/data-sheets/tmc5160a_datasheet_rev1.18.pdf#page=64)

## Código G

El panel controla el **eje X**. Ajusta la calibración antes de ejecutar movimientos. El navegador analiza el archivo y envía destinos al ESP32, que calcula las rampas de ejecución. Se admiten hasta 1.000 movimientos y 65.536 caracteres según la comprobación del editor.

| Código | Función |
| --- | --- |
| `G0` | Movimiento a la velocidad seleccionada en el panel |
| `G1` | Movimiento con avance `F` |
| `G20` / `G21` | Pulgadas / milímetros |
| `G90` / `G91` | Posición absoluta / desplazamiento relativo |
| `M2` / `M30` | Fin del programa, en una línea independiente |

Para ejecutar un movimiento individual, escribe `G91 G0 X10` en **Comando manual** y pulsa **Enter** o **Enviar comando**. Cada envío manual empieza en milímetros y con posición absoluta. Incluye el modo relativo o las pulgadas en la misma línea cuando los necesites. Para `G1`, incluye el avance `F` en esa línea, expresado en unidades por minuto.

Ejemplo para el editor de programas:

```gcode
G21
G91
G0 X10
G0 X-10
M30
```

G0, G1 y F se mantienen entre líneas dentro de un mismo programa. Se admiten comentarios con punto y coma o entre paréntesis. El programa termina con M2, M30 o al llegar al fin del texto.

Comprueba que el eje dispone de recorrido antes de ejecutar el ejemplo. [Prueba.gcode](Prueba.gcode) contiene un ensayo distinto que alterna X=0 y X=100 mm a 5.500 mm/min y termina en X=50 mm. Su avance debe estar dentro del rango disponible con la calibración elegida.

## Organización del proyecto

| Archivo o carpeta | Responsabilidad |
| --- | --- |
| [src/main.cpp](src/main.cpp) | Inicializa el firmware y atiende el bucle principal y el LED RGB. |
| [src/Tmc5160.cpp](src/Tmc5160.cpp) | Configura el driver por SPI, genera STEP desde el temporizador y mantiene la estimación de posición, las rampas y el diagnóstico. |
| [src/GcodePlanner.cpp](src/GcodePlanner.cpp) | Valida los destinos recibidos y ajusta el perfil de velocidad entre tramos consecutivos. |
| [src/MotorWebServer.cpp](src/MotorWebServer.cpp) y [src/PanelHttpServer.cpp](src/PanelHttpServer.cpp) | Sirven el panel y trasladan las peticiones HTTP al bucle principal para ejecutar las órdenes del motor. |
| [include/MotorPanel.h](include/MotorPanel.h) | Contiene el HTML, CSS y JavaScript del panel, incluido el analizador de código G. |
| [src/WifiRadio.cpp](src/WifiRadio.cpp), [src/WifiConnection.cpp](src/WifiConnection.cpp), [src/WifiMenu.cpp](src/WifiMenu.cpp) y [src/WifiStorage.cpp](src/WifiStorage.cpp) | Manejan la radio, la conexión, el menú serie y la persistencia de red. |
| [src/EventLog.cpp](src/EventLog.cpp) y [include/Uptime.h](include/Uptime.h) | Historial circular en RAM y reloj monotónico del firmware. |
| [platformio.ini](platformio.ini), [CMakeLists.txt](CMakeLists.txt), [src/CMakeLists.txt](src/CMakeLists.txt) y [partitions.csv](partitions.csv) | Configuración de compilación, recursos embebidos y distribución de la memoria flash. |
| [sdkconfig.esp32-s3-devkitc-1](sdkconfig.esp32-s3-devkitc-1) | Configuración generada de ESP-IDF, con opciones de flash, PSRAM y consola. |
| [imagenes/](imagenes/) y [Prueba.gcode](Prueba.gcode) | Imágenes de referencia, esquema servido en el panel y programa de ejemplo. |
| [lib/](lib/) y [test/](test/) | Carpetas reservadas para bibliotecas privadas y pruebas de PlatformIO. Contienen archivos informativos. |

## 📜 Licencia y derechos de autor

**Copyright © 2026 Juan Miguel González García**

Este proyecto se distribuye gratuitamente para uso **personal, educativo, experimental y no comercial**.

### ✅ Usos permitidos

- Descargar y probar el software libremente.
- Utilizarlo en proyectos personales y domésticos.
- Estudiar su código fuente.
- Modificarlo para uso particular y no comercial.
- Experimentar con el hardware y desarrollar aplicaciones personales.

### ❌ Usos no permitidos

Sin autorización previa y por escrito del autor, queda prohibido:

- Vender el software original o versiones modificadas.
- Incorporarlo a productos o dispositivos comerciales.
- Utilizarlo en servicios comerciales remunerados.
- Explotar económicamente su código fuente o versiones derivadas.
- Redistribuir públicamente el código original o modificado, salvo los supuestos expresamente permitidos.

### 💼 Licencias comerciales

Para utilizar este proyecto en productos, servicios o actividades comerciales, es necesario solicitar una autorización específica.

**Autor:** Juan Miguel González García\
**Contacto:** [juammigg@gmail.com](mailto:juammigg@gmail.com)

### ⚖️ Condiciones legales

Este proyecto **no se distribuye bajo una licencia Open Source**. Su código fuente es público, pero su utilización está sujeta a condiciones.

Consulta [COPYRIGHT.md](COPYRIGHT.md) para conocer las condiciones completas.

El software se proporciona sin garantías, en la medida permitida por la legislación aplicable.

---

© 2026 Juan Miguel González García. Todos los derechos reservados, excepto los expresamente concedidos.
