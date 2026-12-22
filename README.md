# ReLiveBT Controller

Adaptador Bluetooth multijugador para controles en consolas retro, desarrollado por **TecnoBit Videojuegos**.

Este proyecto es un fork de [BlueRetro](https://github.com/darthcloud/BlueRetro), creado por Jacques Gagnon (darthcloud). El proyecto original está archivado y ya no recibe cambios, así que ReLiveBT continúa su desarrollo con modificaciones propias. Todo el crédito del trabajo base es de su autor y de la comunidad de BlueRetro.

## Qué es

Permite usar controles Bluetooth modernos (Wii, Switch, PS3, PS4, PS5, Xbox One, Xbox Series X|S y controles HID genéricos) en consolas retro, usando un adaptador con el chip ESP32.

## Qué cambia respecto a BlueRetro

- **Nombre Bluetooth:** el adaptador se anuncia como "ReLiveBT".
- **PlayStation 1:** el botón extra usa GPIO23 en lugar de GPIO0.
- **PlayStation 2 (fat y slim):** firmware propio; GPIO13 imita el botón de la consola para prender, resetear y apagar.
- **Sleek GameCube (SGC):** una versión de GameCube con funciones extra:
  - Botón touch de encendido.
  - LED de estado.
  - Puente UART con una pantalla.
- **Compilación simplificada:** una configuración por consola, todas se compilan automáticamente en GitHub Actions.

## Consolas compiladas actualmente

| Nombre | Consola | Configuración |
|---|---|---|
| `gamecube` | GameCube | `configs/hw2/gamecube` |
| `n64` | Nintendo 64 | `configs/hw2/n64` |
| `playstation` | PlayStation 1 | `configs/hw2/playstation` |
| `ps2` | PlayStation 2 fat y slim | `configs/hw2/ps2` |
| `snes` | SNES y SNES Jr (sin publicar, falta probar) | `configs/hw2/snes` |
| `sgc` | Sleek GameCube | `configs/hw2/sgc` |

El resto de las consolas de BlueRetro siguen en el código, pero no se compilan ni se prueban en este fork.


## Actualizar el firmware

Desde Chrome en el [actualizador web](https://tecnobit-videojuegos.github.io/relivebt-flash/).

## Notas de desarrollo

Los detalles técnicos (pines, qué es exclusivo de cada consola, reglas para no generar conflictos) están en [NOTAS.md](NOTAS.md).

## Documentación del proyecto original

La documentación general de BlueRetro (emparejado de controles, configuración, mapeos) sigue siendo válida en gran parte:
[Wiki de BlueRetro](https://github.com/darthcloud/BlueRetro/wiki)

## Licencia

El software se distribuye bajo la licencia [Apache-2.0](LICENSE), igual que BlueRetro. El hardware original de BlueRetro está bajo CERN-OHL-P-2.0.
