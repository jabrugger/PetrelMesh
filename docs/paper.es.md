# PetrelMesh: replicación multi-maestro para Firebird por versiones de fila

**Versión descrita:** 0.9.0-beta · **Plataforma:** C++20, Windows y Linux · Firebird 3.0, 4.0 y 5.0 · [In English](paper.md)

## Resumen

PetrelMesh mantiene las mismas filas en varias bases de datos Firebird mientras las aplicaciones escriben en todas. No reproduce
una historia de eventos: cada fila tiene una **versión**, y lo que viaja es la fila tal como está. La aplicación solo anota qué fila
tocó; un proceso externo numera esas anotaciones en una transacción propia, de modo que los lotes se hacen visibles en orden y sin
huecos. Ante dos ediciones simultáneas gana la más reciente en todos los nodos y la otra se conserva. Un mismo procedimiento resuelve
la carga inicial, la incorporación de nodos y la restauración de backups. El algoritmo se comprobó con un modelo aleatorio y el
programa, con bases Firebird de las tres versiones sometidas a caídas y restauraciones.

## 1. Introducción

La replicación que trae Firebird desde la versión 4 va de una base primaria a sus réplicas. No cubre dos casos frecuentes:

- varias sedes que escriben, cada una en su base;
- versiones distintas del servidor conviviendo durante una migración.

PetrelMesh se ocupa de ambos. Es un proceso externo a los servidores: no necesita un plugin de Firebird, y usa `fbclient` como
cualquier aplicación.

La dificultad de replicar desde fuera es **saber qué cambió y en qué orden**. Un número tomado de un generador dentro de la
transacción de la aplicación no sirve de orden: las transacciones confirman en otro, y un `ROLLBACK` deja un número que nunca aparece.
Quien lee la secuencia no puede distinguir un cambio anulado de uno que todavía no se confirmó. La propuesta de este trabajo es que
la aplicación no numere nada.

## 2. Modelo

Un **nodo** es una base de datos. Un **enlace** lleva cambios de un nodo a otro; dos nodos que se replican mutuamente tienen dos
enlaces. La topología puede ser cualquiera que esté conectada: par, estrella, línea, anillo o malla.

Una **versión** es un par *(tiempo, nodo)*. El tiempo son los milisegundos UTC multiplicados por 65.536, lo que deja lugar para un
contador. Gana el tiempo mayor y, a igualdad, la identidad de nodo más antigua. Es un orden total y todos los nodos lo calculan igual.

El sistema se apoya en un invariante:

> Si una fila no tiene anotaciones sin numerar, su contenido es exactamente el que nombra su versión.

Por lo tanto, la misma versión significa el mismo contenido en cualquier nodo, y comparar versiones alcanza para saber qué falta.

## 3. Arquitectura

```mermaid
flowchart LR
  APP[Aplicación] -->|escribe| T[Tablas de negocio]
  T -->|trigger: solo INSERT| C[REPL_CAPTURE]
  C -->|numeración| V[REPL_VERSION: versión y lote de cada fila]
  V -->|un cursor por enlace| L[Enlace]
  T -->|contenido, solo si hace falta| L
  L -->|filas + cursor en una transacción| D[(Destino)]
  D -->|lo recibido también se numera| D2[Otros nodos]
```

Un solo proceso atiende toda la configuración, con un hilo por nodo, que numera y purga, y uno por enlace. Si hay
otro proceso con los mismos enlaces, espera como suplente. Los cambios se advierten
con eventos de Firebird o, si no están disponibles, por sondeo.

Las tablas de control están en cada nodo. La aplicación solo escribe en `REPL_CAPTURE`, y siempre filas nuevas.

| Tabla                         | Función                                                    |
| ----------------------------- | ---------------------------------------------------------- |
| `REPL_CAPTURE`                | Anotaciones de la aplicación                               |
| `REPL_VERSION`                | Versión, lote y versión base de cada fila cambiada         |
| `REPL_NODE`, `REPL_SEAL`      | Identidad del nodo, último lote y sello de cada lote       |
| `REPL_CURSOR`, `REPL_ACK`     | Hasta dónde llegó cada enlace, en el destino y en el origen |
| `REPL_SCOPE`                  | Tablas y columnas con que se concilió cada enlace           |
| `REPL_OWED`                   | Filas que todavía no se pudieron aplicar                   |
| `REPL_CONFLICT`               | Ediciones que perdieron, con su contenido                  |
| `REPL_CLAIM`                  | Proceso que atiende los enlaces entre dos nodos            |
| `REPL_TABLE`, `REPL_IN`       | Tablas replicadas; lote en curso (temporal)                |

## 4. Método

### 4.1 Captura

Cada tabla replicada tiene un trigger que inserta en `REPL_CAPTURE` la clave de la fila tocada. No actualiza ninguna fila compartida,
así que no puede provocar un conflicto de actualización entre transacciones de la aplicación.

Mientras se aplica un lote, el trigger ignora **solo el cambio exacto que se está aplicando**. Una cascada o un trigger de negocio que
escribe en otra tabla son cambios propios del nodo y se capturan. Así se evita el bucle sin perder efectos secundarios.

La clave se guarda como bytes, con sus columnas convertidas a texto y separadas sin ambigüedad. Los valores que Firebird considera
iguales deben dar la misma clave. Por eso se quitan los espacios finales y se normalizan las mayúsculas y los acentos cuando la
colación los ignora; qué letras son equivalentes se le pregunta a cada base.

### 4.2 Numeración

En una transacción `snapshot`, el hilo del nodo toma el número de lote siguiente de una fila bloqueada y asigna a cada fila anotada

*versión = máx(hora de la anotación, versión anterior + 1)*.

- Como una sola transacción por vez puede numerar, **los lotes se hacen visibles en orden y sin huecos**, sin importar cuánto duren
  las transacciones de la aplicación ni en qué orden confirmen.
- El `+ 1` asegura que una edición le gane al valor que reemplazó aunque el reloj esté atrasado.
- Lo recibido de otros nodos también recibe lote, **sin cambiar de versión**, y así sigue hacia los demás.

### 4.3 Envío y aplicación

Viajan primero claves y versiones, y el contenido solo de las filas que el destino necesita. Una fila con anotaciones pendientes no se
envía, porque su contenido es más nuevo que su versión.

En el destino, una transacción sin esperas:

1. bloquea las versiones de las filas del lote;
2. decide para cada una: aplicar, descartar por vieja o aplazar por tener una edición local sin numerar;
3. escribe altas y cambios de padres a hijos, y borrados de hijos a padres;
4. **vuelve a mirar después de escribir**. Si alguien confirmó entretanto una edición de esas filas, deshace todo y repite sin ellas.
   Las filas ya están bloqueadas, así que la segunda respuesta es definitiva;
5. guarda el cursor y confirma.

Filas y cursor pertenecen a la misma transacción: una caída no puede separarlos, y no hay lotes perdidos ni repetidos.

Lo que no se pudo escribir se guarda por clave en `REPL_OWED`, no detiene al resto y se reintenta con el contenido del momento. Si
falta el padre de una clave foránea, se busca en el mismo origen.

### 4.4 Conflictos

Cada versión recuerda aquella sobre la que se hizo. Hay conflicto solo si el destino tenía una edición que la entrante no conocía; un
cambio posterior común no lo es.

| Política  | Resultado                                                           |
| --------- | ------------------------------------------------------------------- |
| `newest`  | Queda la edición más reciente (predeterminada)                      |
| `one_way` | El origen siempre tiene razón                                       |
| `manual`  | Como `newest`, y el conflicto queda abierto hasta que se lo revise  |

La edición que pierde se guarda completa y puede restaurarse como una nueva. No existe una política de prioridad entre nodos: si un
nodo pudiera ganarle a una versión posterior, otro podría volver a un valor ya reemplazado y no habría convergencia.

### 4.5 Conciliación

Un único procedimiento cubre el enlace nuevo, la tabla agregada, el nodo restaurado y el que vuelve tras una ausencia larga. Las tablas
vacías de un lado se copian enteras con sus versiones. En las demás se comparan huellas por grupos de claves y, solo donde
difieren, fila por fila. Las aplicaciones pueden seguir escribiendo.

Cada diferencia la decide la versión mayor. Si solo un lado la tiene, gana cuando es más nueva que todo lo que el otro ya olvidó.
Cuando ninguna versión alcanza para decidir, responde el operador: `replica` (vale el origen) o `merge` (se unen las filas).
Mientras no responda, no se modifica nada. Ninguna de las dos respuestas pisa una edición que tenga una versión más nueva.

La fila resuelta recibe la **menor versión que zanja la diferencia**, no la hora actual. Con la hora actual, un contenido viejo podría
ganarle a una edición legítima hecha en un tercer nodo.

### 4.6 Restauración de un backup

Un nodo restaurado perdió cambios y va a reutilizar números de lote. Cada lote lleva un sello aleatorio y el destino recuerda el del más
nuevo que **vio**. Si al conectar ese sello falta o es otro, el origen retrocedió; si el cursor del destino está detrás de lo que
el origen tenía confirmado, retrocedió el destino. El nodo toma entonces una identidad nueva y se concilia, y los demás le devuelven lo
que perdió.

### 4.7 Purga

Una versión puede olvidarse cuando superó la retención, nadie la adeuda y ningún nodo puede enviar algo más viejo. Se comprueba solo con
los vecinos directos: todos confirmaron hasta el lote *B* y, después, este nodo consumió lo que cada uno ya tenía numerado. La
confirmación de un vecino que fue restaurado no vale. Cada nodo
recuerda la mayor versión que olvidó, dato que usa la conciliación.

### 4.8 Relojes

El reloj decide solo entre ediciones hechas sin conocerse. Se mide la diferencia de cada servidor y se corrige al numerar. Si es
excesiva, ese nodo deja de numerar: la aplicación sigue trabajando y sus anotaciones esperan.

## 5. Garantías y límites

Si los nodos están conectados por algún camino y ninguna fila queda detenida por un error:

| Garantiza                                                       | No garantiza                                                                   |
| --------------------------------------------------------------- | ------------------------------------------------------------------------------ |
| Convergencia: todos terminan con las mismas filas               | Conservar en la fila dos ediciones simultáneas: una gana y la otra se guarda   |
| Sin retrocesos a un valor que el nodo ya había reemplazado      | Los límites de la transacción de origen: los cambios llegan en grupos          |
| La captura no agrega conflictos de actualización a la aplicación | Que la aplicación nunca espere: el replicador es un escritor más               |
| Recuperación tras restaurar un backup dentro de la retención    | Replicar DDL ni evitar que dos nodos generen la misma clave                    |

Tras una restauración se garantiza el resultado final, no cada paso intermedio; lo editado después del backup que nunca salió del
nodo se pierde, como en cualquier restauración. Además:

- cada tabla necesita una clave primaria, o columnas únicas declaradas, de un tipo exacto;
- un trigger de negocio que altera la misma fila que se aplica no se advierte y puede dejar nodos distintos; `init-db` los busca;
- un solo proceso atiende los enlaces entre dos nodos, y los reconoce por su nombre en la configuración;
- si un nodo borra un padre y otro le agrega hijos, el padre vuelve: se prefiere no perder datos;
- un enlace que lleva solo algunas columnas rompe «misma versión, mismo contenido» si el destino reenvía esa tabla con otras.

## 6. Evaluación

Resultados del 23 de diciembre de 2026, con Firebird 3.0.14, 4.0.7 y 5.0.4, todo en una misma máquina con Windows 11.

### 6.1 Modelo del algoritmo

`tests/model.cpp` simula de 2 a 5 nodos con topologías al azar, relojes corridos, mensajes demorados, fallos, purgas y
restauraciones. Al final exige las mismas filas en todos los nodos, ninguna causalidad perdida y ninguna versión con dos contenidos. También corre
con cada regla quitada, para comprobar que la regla hace falta y que el modelo lo notaría.

Con todas las reglas, **0 fallos en 450.000 corridas**: 150.000 sin restauraciones, 150.000 con backups recientes y 150.000 con backups
más viejos que la retención. Las 16 variantes a las que les falta una regla se detectan:

| Regla que se quita                              | Fallos en 150.000 |
| ----------------------------------------------- | ----------------- |
| No enviar filas con ediciones sin numerar       | 125.287           |
| Mirar ediciones sin numerar antes de aplicar    | 106.493           |
| La versión manda sobre la prioridad de nodo     | 96.568            |
| Purgar solo con confirmación de los vecinos     | 76.823            |
| Releer todas las versiones después de conciliar | 14.924            |
| `versión anterior + 1`                          | 4.154             |
| Purgar solo tras consumir lo entrante           | 2.045             |
| Conciliar con la menor versión posible          | 957               |
| Detectar restauraciones                         | 888               |
| Copiar las filas con sus versiones              | 93                |
| Respetar lo ya olvidado al conciliar            | 28                |
| No suponer que el autor conserva lo suyo        | 24                |
| Anotar las filas salteadas                      | 10                |
| Avisar a los otros vecinos tras una copia       | 8                 |
| Recordar el lote visto, no el aplicado          | 4                 |
| Numerar lo restaurado antes de conciliar        | 1                 |

Las últimas son las más importantes: en producción aparecerían rara vez y sin explicación.

### 6.2 Resistencia

`tests/soak-mixed.ps1` arma un anillo con Firebird 3, 4, 5 y 5 bajo una carga que choca a propósito, con rollbacks y transacciones
largas. Mientras tanto mata sin aviso al replicador y a los servidores, y restaura un backup viejo de un nodo.

| Corridas | Duración total | Transacciones | Muertes del replicador | Muertes de servidores | Backups restaurados | Resultado                        |
| -------- | -------------- | ------------- | ---------------------- | --------------------- | ------------------- | -------------------------------- |
| 4        | 26 min         | 62.560        | 35                     | 13                    | 4 (FB 3, 4 y 5)     | Los cuatro nodos iguales, siempre |

### 6.3 Datos reales

Sobre copias de una base de producción de 40 tablas se replicó FB3 ↔ FB5 y FB5 ↔ una base vacía. Las 34 tablas con clave primaria
terminaron iguales en los tres nodos después de la copia inicial, de ediciones que chocaban en todos ellos, de 1.281 borrados y de matar
el proceso a mitad de los cambios. Las otras 6 se informaron al configurar.

También se probó una base de producción de 116 tablas y 28 millones de filas, con Firebird 5. Una de las tablas no tiene clave primaria y quedó afuera.

| Paso                                                 | Tiempo   | Memoria | Resultado                                         |
| ---------------------------------------------------- | -------- | ------- | ------------------------------------------------- |
| Conciliar dos copias iguales                         | 5 min 44 s | 22 MB   | Sin diferencias                                   |
| Ediciones cruzadas en 44 tablas (63.138 versiones)   | 23 s     | 37 MB   | 20.921 conflictos guardados; 115 tablas iguales   |
| Copiar todo a una base vacía                         | 47 min   | 41 MB   | 114 tablas iguales y una distinta                 |

La tabla distinta tiene un trigger de la aplicación que reescribe la fecha y el usuario de cada fila que entra. `init-db` lo había advertido.

### 6.4 Rendimiento

Malla completa, un servidor Firebird 5 por nodo, 20.000 filas de una tabla angosta (`tests/bench-multinode.ps1`). Cada fila cuenta una
vez por destino.

| Nodos / enlaces | Copia (filas/s) | Cambios (filas/s) | Escritura simultánea (filas/s) | Latencia mediana / máxima | Memoria |
| --------------- | --------------- | ----------------- | ------------------------------ | ------------------------- | ------- |
| 2 / 2           | 12.359          | 8.354             | 5.832                          | 8–11 / 17–190 ms          | 45 MB   |
| 3 / 6           | 22.244          | 11.157            | 11.402                         | 7 / 16 ms                 | 98 MB   |
| 4 / 12          | 26.363          | 18.189            | 10.369                         | 7 / 33 ms                 | 157 MB  |

En reposo usó entre 0,1 y 0,6 % de CPU. Son pocas corridas en una sola máquina y sin red de por medio: conviene leerlas como órdenes de
magnitud.

### 6.5 Cuánto le cuesta el trigger a la aplicación

`tests/bench-trigger.ps1` ejecuta las mismas sentencias con el trigger inactivo y activo, dentro del servidor, sobre una tabla de 10 columnas con
clave primaria y dos índices. Microsegundos por fila, mediana de 5 vueltas:

| Trabajo                          | FB 5: sin → con | FB 4: sin → con | FB 3: sin → con |
| -------------------------------- | --------------- | --------------- | --------------- |
| Altas, una transacción           | 11 → 24         | 12 → 25         | 12 → 24         |
| Cambios, una transacción         | 7 → 20          | 7 → 21          | 7 → 21          |
| Bajas, una transacción           | 4 → 18          | 4 → 17          | 4 → 17          |
| Cambios, una transacción por fila | 413 → 723      | 352 → 806       | 313 → 653       |

Cada fila escrita cuesta **unos 13 µs más**. En trabajos masivos dentro del servidor, que casi no hacen otra cosa, eso duplica o triplica el tiempo. En
transacciones muy cortas pesa la confirmación, que tiene más páginas para escribir en disco: **de 0,3 a 0,5 ms más**. Una aplicación que manda
sus sentencias de a una por la red también paga la ida y vuelta, así que en proporción lo nota menos.

### 6.6 Lo que falta comprobar

- Una semana continua de carga, y la purga con datos que de verdad superen los 30 días.
- Un corte de energía: matar procesos no prueba el disco ni su caché.
- El rendimiento entre máquinas distintas.
- El modelo no incluye claves foráneas ni valores únicos; esos casos solo tienen pruebas sobre Firebird.

## 7. Alternativas consideradas

| Alternativa                                      | Por qué no                                                                              |
| ------------------------------------------------ | --------------------------------------------------------------------------------------- |
| Que el trigger escriba la versión                | Agrega una fila compartida, y con ella errores nuevos en la aplicación                  |
| Numerar en un trigger `ON TRANSACTION COMMIT`    | Obliga a confirmar de a una transacción                                                 |
| Número de confirmación de Firebird               | No existe en FB3                                                                        |
| Plugin de replicación del servidor               | Corre dentro del servidor, donde un error lo detendría, y no existe en FB3              |
| Una bandeja de salida por enlace                 | Multiplica las escrituras por la cantidad de enlaces; alcanza con un lote y un cursor   |
| Vector de versiones por nodo                     | Crece con los nodos; la versión base alcanza para detectar los conflictos               |

## 8. Conclusión

Separar la anotación, que hace la aplicación, de la numeración, que hace el replicador, elimina el problema del orden de confirmación
en lugar de administrarlo. Con filas versionadas, reenviar, reintentar, incorporar un nodo y recuperarse de un backup dejan de ser casos
especiales: todos consisten en comparar versiones. El precio es explícito: se conserva una sola de dos ediciones simultáneas y no se
preserva la transacción de origen. Queda como trabajo futuro versionar por columna en las tablas que lo necesiten.

El funcionamiento detallado está en [How PetrelMesh works](architecture.md); la puesta en marcha, en
[Installation and operations](installation-and-operations.md).
