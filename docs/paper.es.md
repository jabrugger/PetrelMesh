# PetrelMesh: replicación multimaestro para Firebird basada en versiones de fila

**Versión descrita:** 0.9.0-beta · **Plataforma:** C++20, Windows y Linux · Firebird 3.0, 4.0 y 5.0 · [In English](paper.md)

## Resumen

PetrelMesh mantiene las mismas filas en varias bases de datos Firebird mientras las aplicaciones escriben en todas ellas. No reproduce
un historial de eventos: cada fila tiene una **versión**, y lo que se transmite es el estado actual de la fila. La aplicación solo registra
qué fila modificó; un proceso externo numera esos registros en una transacción propia, de modo que los lotes se hacen visibles en orden y
sin huecos. Ante dos modificaciones concurrentes prevalece la más reciente en todos los nodos, y la otra se conserva. Un mismo
procedimiento resuelve la carga inicial, la incorporación de nodos y la restauración de copias de seguridad. El algoritmo se verificó
mediante un modelo de simulación aleatoria, y el programa, con bases de datos de las tres versiones de Firebird sometidas a
interrupciones y restauraciones.

## 1. Introducción

La replicación integrada en Firebird desde la versión 4 opera desde una base de datos primaria hacia sus réplicas. No cubre dos
situaciones frecuentes:

- varias sedes que escriben, cada una en su propia base de datos;
- la coexistencia de distintas versiones del servidor durante una migración.

PetrelMesh aborda ambas. Es un proceso externo a los servidores: no requiere un plugin de Firebird y utiliza `fbclient` como cualquier
aplicación cliente.

La dificultad de replicar desde el exterior del servidor consiste en **determinar qué cambió y en qué orden**. Un número obtenido de un
generador dentro de la transacción de la aplicación no sirve como criterio de orden: las transacciones pueden confirmarse en un orden
distinto, y un `ROLLBACK` deja un número que nunca llega a aparecer. Quien lee la secuencia no puede distinguir un cambio revertido de uno
aún no confirmado. La propuesta de este trabajo es que la aplicación no asigne ningún número de orden.

## 2. Modelo

Un **nodo** es una base de datos. Un **enlace** transporta cambios de un nodo a otro; dos nodos que se replican mutuamente tienen dos
enlaces. Se admite cualquier topología conexa: par, estrella, línea, anillo o malla.

Una **versión** es un par *(tiempo, nodo)*. El tiempo se expresa en milisegundos UTC multiplicados por 65.536, lo que reserva espacio para
un contador. Prevalece el tiempo mayor y, en caso de igualdad, la identidad de nodo más antigua. Se trata de un orden total que todos los
nodos calculan de la misma manera.

El sistema se apoya en un invariante:

> Si una fila no tiene registros de captura sin numerar, su contenido es exactamente el que identifica su versión.

En consecuencia, una misma versión implica el mismo contenido en cualquier nodo, y basta comparar versiones para determinar qué falta.

## 3. Arquitectura

```mermaid
flowchart LR
  APP[Aplicación] -->|escribe| T[Tablas de negocio]
  T -->|trigger: solo INSERT| C[REPL_CAPTURE]
  C -->|numeración| V[REPL_VERSION: versión y lote de cada fila]
  V -->|un cursor por enlace| L[Enlace]
  T -->|contenido, solo si es necesario| L
  L -->|filas + cursor en una transacción| D[(Destino)]
  D -->|lo recibido también se numera| D2[Otros nodos]
```

Un único proceso atiende toda la configuración, con un hilo por nodo, encargado de la numeración y la purga, y otro por enlace. Si existe
otro proceso con los mismos enlaces, permanece en espera como suplente. Los cambios se detectan mediante eventos de Firebird o, si no están
disponibles, por sondeo periódico.

Las tablas de control residen en cada nodo. La aplicación solo escribe en `REPL_CAPTURE`, y únicamente inserta filas nuevas.

| Tabla                     | Función                                                                        |
| ------------------------- | ------------------------------------------------------------------------------ |
| `REPL_CAPTURE`            | Registros de captura generados por la aplicación                               |
| `REPL_VERSION`            | Versión, lote y versión base de cada fila modificada                           |
| `REPL_NODE`, `REPL_SEAL`  | Identidad del nodo, último lote y sello de cada lote                           |
| `REPL_CURSOR`, `REPL_ACK` | Posición alcanzada por cada enlace, almacenada en el destino y en el origen    |
| `REPL_SCOPE`              | Tablas y columnas con las que se concilió cada enlace                          |
| `REPL_OWED`               | Filas recibidas cuya aplicación está pendiente                                 |
| `REPL_CONFLICT`           | Modificaciones descartadas en un conflicto, con su contenido                   |
| `REPL_CLAIM`              | Proceso que atiende los enlaces entre dos nodos                                |
| `REPL_TABLE`, `REPL_IN`   | Tablas replicadas; lote en curso (temporal)                                    |

## 4. Método

### 4.1 Captura

Cada tabla replicada tiene un trigger que inserta en `REPL_CAPTURE` la clave de la fila modificada. El trigger no actualiza ninguna fila
compartida, por lo que no puede provocar conflictos de actualización entre transacciones de la aplicación.

Durante la aplicación de un lote, el trigger ignora **únicamente el cambio exacto que se está aplicando**. Una acción en cascada o un
trigger de negocio que escribe en otra tabla constituyen cambios propios del nodo y se capturan. De este modo se evitan los ciclos de
replicación sin perder los efectos secundarios.

La clave se almacena como una secuencia de bytes, con sus columnas convertidas a texto y delimitadas sin ambigüedad. Los valores que
Firebird considera iguales deben producir la misma clave. Por ello se eliminan los espacios finales y se normalizan las mayúsculas y los
acentos cuando la intercalación (*collation*) no los distingue; las equivalencias entre caracteres se consultan a cada base de datos.

### 4.2 Numeración

En una transacción `snapshot`, el hilo del nodo obtiene el número de lote siguiente de una fila bloqueada y asigna a cada fila capturada

*versión = máx(hora de la captura, versión anterior + 1)*.

- Dado que solo una transacción a la vez puede numerar, **los lotes se hacen visibles en orden y sin huecos**, con independencia de la
  duración de las transacciones de la aplicación y del orden en que se confirmen.
- El término `+ 1` garantiza que una modificación prevalezca sobre el valor que reemplazó, aunque el reloj esté atrasado.
- Los cambios recibidos de otros nodos también se asignan a un lote, **sin modificar su versión**, y de esa forma se propagan a los demás.

### 4.3 Transmisión y aplicación

Primero se transmiten las claves y las versiones; el contenido se envía solo para las filas que el destino necesita. Una fila con registros
de captura sin numerar no se envía, porque su contenido es más reciente que su versión.

En el destino, una transacción sin espera de bloqueos (`NO WAIT`):

1. bloquea las versiones de las filas del lote;
2. decide, para cada fila, si corresponde aplicarla, descartarla por obsoleta o aplazarla porque existe una modificación local sin numerar;
3. ejecuta las inserciones y actualizaciones de tablas padre a tablas hija, y las eliminaciones en el orden inverso;
4. **repite la comprobación después de escribir**. Si entretanto otra transacción confirmó una modificación de esas filas, revierte todo el
   trabajo y lo repite sin ellas. Como las filas ya están bloqueadas, la segunda comprobación es definitiva;
5. guarda el cursor y confirma la transacción.

Las filas y el cursor pertenecen a la misma transacción: una interrupción no puede separarlos, y no se pierden ni se repiten lotes.

Las filas que no pudieron escribirse se registran por clave en `REPL_OWED`, no detienen el resto del lote y se reintentan con el contenido
vigente en ese momento. Si falta la fila padre de una clave foránea, se solicita al mismo origen.

### 4.4 Conflictos

Cada versión conserva la referencia a la versión a partir de la cual se generó. Existe un conflicto solo si el destino tenía una modificación
que la entrante desconocía; una modificación posterior ordinaria no lo es.

| Política  | Resultado                                                                    |
| --------- | ---------------------------------------------------------------------------- |
| `newest`  | Prevalece la modificación más reciente (valor predeterminado)                |
| `one_way` | Prevalece siempre el origen                                                  |
| `manual`  | Igual que `newest`, pero el conflicto queda abierto hasta que se lo revise   |

La modificación descartada se guarda completa y puede restaurarse como una modificación nueva. No existe una política de prioridad entre
nodos: si un nodo pudiera prevalecer sobre una versión posterior, otro podría volver a un valor ya reemplazado y no habría convergencia.

### 4.5 Conciliación

Un único procedimiento cubre los enlaces nuevos, las tablas agregadas, los nodos restaurados y los que se reincorporan tras una ausencia
prolongada. Las tablas vacías en uno de los nodos se copian completas, con sus versiones. En las demás se comparan resúmenes (*hashes*) por
grupos de claves y, solo donde difieren, fila por fila. Las aplicaciones pueden seguir escribiendo durante el proceso.

Cada diferencia se resuelve a favor de la versión mayor. Si solo uno de los nodos tiene versión para una fila, prevalece cuando es más
reciente que todo lo que el otro ya purgó. Cuando ninguna versión permite decidir, debe hacerlo el operador: `replica` (prevalece el origen)
o `merge` (se unen las filas de ambos). Hasta que responda no se modifica ningún dato. Ninguna de las dos opciones sobrescribe una
modificación que tenga una versión más reciente.

La fila resuelta recibe la **menor versión que resuelve la diferencia**, y no la hora actual. Con la hora actual, un contenido antiguo
podría prevalecer sobre una modificación legítima realizada en un tercer nodo.

### 4.6 Restauración de una copia de seguridad

Un nodo restaurado ha perdido cambios y volverá a utilizar números de lote ya emitidos. Cada lote lleva un sello aleatorio, y el destino
conserva el del lote más reciente que **observó**. Si al conectarse ese sello no existe o es distinto, el origen retrocedió; si el cursor del
destino es anterior a lo que el origen tenía confirmado, retrocedió el destino. El nodo afectado adopta entonces una identidad nueva y se
concilia, y los demás le devuelven los cambios perdidos.

### 4.7 Purga

Una versión puede eliminarse cuando superó el período de retención, no está pendiente de aplicación y ningún nodo puede enviar otra más
antigua. Esto se comprueba únicamente con los vecinos directos: todos confirmaron hasta el lote *B* y, después, este nodo procesó lo que cada
uno ya tenía numerado. La confirmación de un vecino que fue restaurado no se considera válida. Cada nodo conserva la mayor versión que
purgó, dato que utiliza la conciliación.

### 4.8 Relojes

El reloj solo interviene en la decisión entre modificaciones concurrentes. Se mide la diferencia horaria de cada servidor y se corrige al
numerar. Si es excesiva, el nodo deja de numerar: la aplicación continúa trabajando y sus registros de captura quedan en espera.

## 5. Garantías y límites

Siempre que los nodos estén conectados por algún camino y ninguna fila quede detenida por un error:

| Se garantiza                                                                     | No se garantiza                                                                                     |
| -------------------------------------------------------------------------------- | --------------------------------------------------------------------------------------------------- |
| La convergencia: todos los nodos terminan con las mismas filas                   | Conservar en la fila dos modificaciones concurrentes: una prevalece y la otra se guarda aparte      |
| Que un nodo no vuelva a un valor que ya había reemplazado                        | Los límites de la transacción de origen: los cambios se aplican en grupos                           |
| Que la captura no agregue conflictos de actualización a la aplicación            | Que la aplicación nunca deba esperar: el replicador es un escritor más                              |
| La recuperación tras restaurar una copia de seguridad dentro de la retención     | La replicación de DDL ni la prevención de claves idénticas generadas en dos nodos                   |

Tras una restauración se garantiza el resultado final, no cada estado intermedio. Las modificaciones posteriores a la copia de seguridad que
nunca salieron del nodo se pierden, como en cualquier restauración. Además:

- cada tabla requiere una clave primaria, o columnas únicas declaradas en la configuración, de un tipo de datos exacto;
- un trigger de negocio que altera la misma fila que se está aplicando no se detecta durante la replicación y puede producir divergencias
  entre nodos; `init-db` los identifica;
- un solo proceso atiende los enlaces entre dos nodos, a los que reconoce por su nombre en la configuración;
- si un nodo elimina una fila padre y otro le agrega filas hija, la fila padre se restituye: se da prioridad a no perder datos;
- un enlace que replica solo algunas columnas invalida la propiedad «misma versión, mismo contenido» si el destino reenvía esa tabla con un
  conjunto de columnas distinto.

## 6. Evaluación

Resultados del 23 de diciembre de 2026, con Firebird 3.0.14, 4.0.7 y 5.0.4, en un único equipo con Windows 11.

### 6.1 Modelo del algoritmo

`tests/model.cpp` simula de 2 a 5 nodos con topologías aleatorias, relojes desfasados, mensajes demorados, fallos, purgas y restauraciones. Al
finalizar exige que todos los nodos tengan las mismas filas, que no se haya violado la causalidad y que ninguna versión corresponda a dos
contenidos. También se ejecuta suprimiendo cada regla por separado, para comprobar que la regla es necesaria y que el modelo detecta su
ausencia.

Con todas las reglas se obtuvieron **0 fallos en 450.000 ejecuciones**: 150.000 sin restauraciones, 150.000 con copias de seguridad recientes
y 150.000 con copias más antiguas que el período de retención. El modelo detecta las 16 variantes a las que les falta una regla:

| Regla suprimida                                                       | Fallos en 150.000 |
| --------------------------------------------------------------------- | ----------------- |
| No enviar filas con modificaciones sin numerar                        | 125.287           |
| Comprobar si hay modificaciones sin numerar antes de aplicar          | 106.493           |
| Dar precedencia a la versión sobre la prioridad de nodo               | 96.568            |
| Purgar solo con la confirmación de los vecinos                        | 76.823            |
| Releer todas las versiones después de conciliar                       | 14.924            |
| `versión anterior + 1`                                                | 4.154             |
| Purgar solo después de procesar los cambios entrantes                 | 2.045             |
| Conciliar con la menor versión posible                                | 957               |
| Detectar restauraciones                                               | 888               |
| Copiar las filas con sus versiones                                    | 93                |
| Tener en cuenta lo ya purgado al conciliar                            | 28                |
| No suponer que el autor de un cambio aún lo conserva                  | 24                |
| Registrar las filas omitidas                                          | 10                |
| Notificar a los demás vecinos después de una copia                    | 8                 |
| Conservar el último lote observado, no el último aplicado             | 4                 |
| Numerar los cambios del nodo restaurado antes de conciliar            | 1                 |

Las últimas son las más importantes: en producción, los errores correspondientes aparecerían de forma esporádica y sin causa aparente.

### 6.2 Resistencia ante fallos inducidos

`tests/soak-mixed.ps1` configura un anillo de cuatro nodos (Firebird 3, 4, 5 y 5) con una carga diseñada para generar conflictos, que incluye
transacciones revertidas y transacciones prolongadas. Durante la ejecución, la prueba termina de forma abrupta el proceso del replicador y los
procesos de Firebird, y restaura una copia de seguridad antigua de uno de los nodos.

| Ejecuciones | Duración total | Transacciones | Terminaciones forzadas del replicador | Terminaciones forzadas de Firebird | Copias de seguridad restauradas | Resultado                                   |
| ----------- | -------------- | ------------- | ------------------------------------- | ---------------------------------- | ------------------------------- | ------------------------------------------- |
| 4           | 26 min         | 62.560        | 35                                    | 13                                 | 4 (FB 3, 4 y 5)                 | Los cuatro nodos iguales en todos los casos |

Las terminaciones forzadas son interrupciones provocadas por la prueba, no fallos espontáneos de los programas.

### 6.3 Datos reales

Con copias de una base de datos de producción de 40 tablas se replicó entre Firebird 3 y Firebird 5, y entre Firebird 5 y una base de datos
vacía. Las 34 tablas con clave primaria quedaron iguales en los tres nodos después de la copia inicial, de modificaciones en conflicto en todos
ellos, de 1.281 eliminaciones y de la terminación forzada del proceso mientras aplicaba cambios. Las otras 6 se informaron durante la
configuración.

También se utilizó una base de datos de producción de 116 tablas y 28 millones de filas, con Firebird 5. Una de las tablas no tiene clave
primaria y quedó excluida.

| Operación                                                      | Tiempo     | Memoria | Resultado                                          |
| -------------------------------------------------------------- | ---------- | ------- | -------------------------------------------------- |
| Conciliación de dos copias iguales                             | 5 min 44 s | 22 MB   | Sin diferencias                                    |
| Modificaciones cruzadas en 44 tablas (63.138 versiones)        | 23 s       | 37 MB   | 20.921 conflictos registrados; 115 tablas iguales  |
| Copia completa a una base de datos vacía                       | 47 min     | 41 MB   | 114 tablas iguales y una distinta                  |

La tabla distinta tiene un trigger de la aplicación que reescribe la fecha y el usuario de cada fila insertada. `init-db` lo había advertido.

### 6.4 Rendimiento

Malla completa, con un servidor Firebird 5 por nodo y 20.000 filas de una tabla con pocas columnas (`tests/bench-multinode.ps1`). Cada fila se
contabiliza una vez por destino.

| Nodos / enlaces | Copia (filas/s) | Cambios (filas/s) | Escritura simultánea (filas/s) | Latencia mediana / máxima | Memoria |
| --------------- | --------------- | ----------------- | ------------------------------ | ------------------------- | ------- |
| 2 / 2           | 12.359          | 8.354             | 5.832                          | 8–11 / 17–190 ms          | 45 MB   |
| 3 / 6           | 22.244          | 11.157            | 11.402                         | 7 / 16 ms                 | 98 MB   |
| 4 / 12          | 26.363          | 18.189            | 10.369                         | 7 / 33 ms                 | 157 MB  |

En reposo, el consumo fue de entre 0,1 y 0,6 % de CPU. Se trata de pocas ejecuciones en un solo equipo y sin red intermedia, por lo que los
valores deben interpretarse como órdenes de magnitud.

### 6.5 Sobrecarga del trigger de captura

`tests/bench-trigger.ps1` ejecuta las mismas sentencias con el trigger inactivo y activo, dentro del servidor, sobre una tabla de 10 columnas
con clave primaria y dos índices. Los valores son microsegundos por fila, mediana de 5 repeticiones:

| Operación                               | FB 5: sin → con | FB 4: sin → con | FB 3: sin → con |
| --------------------------------------- | --------------- | --------------- | --------------- |
| Inserción, una transacción              | 11 → 24         | 12 → 25         | 12 → 24         |
| Actualización, una transacción          | 7 → 20          | 7 → 21          | 7 → 21          |
| Eliminación, una transacción            | 4 → 18          | 4 → 17          | 4 → 17          |
| Actualización, una transacción por fila | 413 → 723       | 352 → 806       | 313 → 653       |

Cada fila escrita tiene un costo adicional de **unos 13 µs**. En procesos masivos ejecutados dentro del servidor, que casi no realizan otro
trabajo, el tiempo total se multiplica por un factor de entre 2 y 4,5. En transacciones muy cortas predomina el costo de la confirmación, que debe
escribir más páginas en disco: **entre 0,3 y 0,5 ms adicionales**. En una aplicación que envía sus sentencias de una en una por la red, a esos
tiempos se suma la latencia de cada viaje de ida y vuelta, por lo que el aumento relativo es menor.

### 6.6 Verificaciones pendientes

- Una semana de carga continua, y la purga con datos que superen efectivamente los 30 días.
- Un corte del suministro eléctrico: terminar los procesos no pone a prueba el disco ni su caché.
- El rendimiento entre equipos distintos.
- El modelo no incluye claves foráneas ni restricciones de unicidad; esos casos solo se prueban directamente sobre Firebird.

## 7. Alternativas consideradas

| Alternativa                                      | Motivo del descarte                                                                                |
| ------------------------------------------------ | -------------------------------------------------------------------------------------------------- |
| Que el trigger escriba la versión                | Introduce una fila compartida y, con ella, errores nuevos en la aplicación                         |
| Numerar en un trigger `ON TRANSACTION COMMIT`    | Obliga a confirmar las transacciones de una en una                                                 |
| Número de confirmación de Firebird               | No existe en Firebird 3                                                                            |
| Plugin de replicación del servidor               | Se ejecuta dentro del servidor, donde un error podría detenerlo, y no existe en Firebird 3         |
| Una cola de salida por enlace                    | Multiplica las escrituras por la cantidad de enlaces; basta con un lote y un cursor                |
| Vector de versiones por nodo                     | Crece con la cantidad de nodos; la versión base es suficiente para detectar los conflictos         |

## 8. Conclusión

Separar la captura, que realiza la aplicación, de la numeración, que realiza el replicador, elimina el problema del orden de confirmación en
lugar de administrarlo. Con filas versionadas, reenviar, reintentar, incorporar un nodo y recuperarse de una restauración dejan de ser casos
especiales: todos se reducen a comparar versiones. El costo es explícito: de dos modificaciones concurrentes solo una permanece en la fila, y
no se preserva la transacción de origen. Como trabajo futuro queda el versionado por columna para las tablas que lo requieran.

El funcionamiento detallado se describe en [How PetrelMesh works](architecture.md), y la puesta en marcha, en
[Installation and operations](installation-and-operations.md) (ambos en inglés).
