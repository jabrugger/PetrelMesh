#include "core/messages.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <unordered_map>

#ifdef _WIN32
#include <windows.h>
#endif

namespace petrelmesh {
namespace {

std::atomic<Language> g_language{Language::English};
thread_local int t_language = -1; // -1: the one of the program

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

Language system_language() {
#ifdef _WIN32
    char chosen[16]{}; // in the installer
    DWORD size = sizeof(chosen);
    if (RegGetValueA(HKEY_LOCAL_MACHINE, "Software\\PetrelMesh", "Language", RRF_RT_REG_SZ, nullptr, chosen, &size) == ERROR_SUCCESS) {
        const std::string c = lower(chosen);
        if (c == "es") return Language::Spanish;
        if (c == "en") return Language::English;
    }
    return PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_SPANISH ? Language::Spanish : Language::English;
#else
    for (const char* name : {"LC_ALL", "LC_MESSAGES", "LANG"}) {
        const char* v = std::getenv(name);
        if (v && *v) return lower(v).starts_with("es") ? Language::Spanish : Language::English;
    }
    return Language::English;
#endif
}

struct Hole {
    size_t begin = std::string_view::npos, end = 0;
    int number = -1; // of {0}, {1}...; -1 in {}
};

Hole next_hole(std::string_view s, size_t from) {
    for (size_t i = s.find('{', from); i != std::string_view::npos; i = s.find('{', i + 1)) {
        if (i + 1 < s.size() && s[i + 1] == '}') return {i, i + 2, -1};
        if (i + 2 < s.size() && s[i + 1] >= '0' && s[i + 1] <= '9' && s[i + 2] == '}') return {i, i + 3, s[i + 1] - '0'};
    }
    return {};
}

// The values of the text if it was written with that pattern.
bool match(std::string_view pattern, std::string_view text, std::vector<std::string>& values) {
    values.clear();
    size_t at = 0, from = 0;
    bool open = false; // a value is waiting for the literal that ends it
    for (;;) {
        const Hole h = next_hole(pattern, from);
        const bool last = h.begin == std::string_view::npos;
        const std::string_view literal = pattern.substr(from, last ? std::string_view::npos : h.begin - from);
        if (!open) {
            if (!text.substr(at).starts_with(literal)) return false;
            at += literal.size();
        } else {
            size_t end;
            if (last) {
                if (text.size() < at + literal.size() || !text.ends_with(literal)) return false;
                end = text.size() - literal.size();
            } else {
                end = text.find(literal, at);
                if (end == std::string_view::npos) return false;
            }
            values.emplace_back(text.substr(at, end - at));
            at = end + literal.size();
        }
        if (last) return at == text.size();
        open = true;
        from = h.end;
    }
}

} // namespace

Language language_from(const std::string& setting) {
    const std::string s = lower(setting);
    return s == "es" ? Language::Spanish : s == "en" ? Language::English : system_language();
}

Language language_of_config(const std::string& path) {
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        std::string word;
        size_t i = line.find_first_not_of(" \t");
        if (i == std::string::npos || line.compare(i, 8, "language") != 0) continue;
        i = line.find_first_not_of(" \t", i + 8);
        if (i == std::string::npos || line[i] != '=') continue;
        for (++i; i < line.size() && line[i] != '#'; ++i) {
            if (std::isalpha(static_cast<unsigned char>(line[i]))) word += line[i];
        }
        return language_from(word);
    }
    return language_from("auto");
}

void set_language(Language lang) { g_language = lang; }
Language current_language() { return t_language < 0 ? g_language.load() : static_cast<Language>(t_language); }

LanguageScope::LanguageScope(Language lang) : previous_(t_language) { t_language = static_cast<int>(lang); }
LanguageScope::~LanguageScope() { t_language = previous_; }

std::string fill_message(std::string_view pattern, const std::vector<std::string>& values) {
    std::string out;
    size_t from = 0, next = 0;
    for (;;) {
        const Hole h = next_hole(pattern, from);
        out += pattern.substr(from, h.begin == std::string_view::npos ? std::string_view::npos : h.begin - from);
        if (h.begin == std::string_view::npos) return out;
        const size_t n = h.number < 0 ? next++ : static_cast<size_t>(h.number);
        if (n < values.size()) out += values[n];
        from = h.end;
    }
}

std::string_view translated_pattern(std::string_view english) {
    if (current_language() == Language::English) return english;
    static const auto index = [] {
        std::unordered_map<std::string_view, std::string_view> m;
        for (const auto& p : all_messages()) m.emplace(p.english, p.spanish);
        return m;
    }();
    const auto it = index.find(english);
    return it == index.end() ? english : it->second;
}

std::string localize(const std::string& english) {
    if (current_language() == Language::English) return english;
    const MessagePair* best = nullptr;
    std::vector<std::string> values, best_values;
    size_t best_size = 0;
    for (const auto& p : all_messages()) {
        if (p.english.size() <= best_size || !match(p.english, english, values)) continue; // the longest one says more
        best = &p;
        best_size = p.english.size();
        best_values = values;
    }
    if (!best) return english;
    for (auto& v : best_values) v = localize(v); // a message may carry another one
    return fill_message(best->spanish, best_values);
}

const std::vector<MessagePair>& all_messages() {
    static const std::vector<MessagePair> messages = {
        // --- configuration
        {"Invalid boolean value in TOML: {}", "Valor booleano no válido en el TOML: {}"},
        {"Empty integer value in TOML", "Número entero vacío en el TOML"},
        {"Trailing characters in TOML integer: {}", "Sobran caracteres en un número entero del TOML: {}"},
        {"Invalid integer value in TOML: {}", "Número entero no válido en el TOML: {}"},
        {"Invalid array value in TOML: {}", "Lista no válida en el TOML: {}"},
        {"Invalid inline table in TOML: {}", "Tabla en línea no válida en el TOML: {}"},
        {"Missing '=' in inline table: {}", "Falta '=' en la tabla en línea: {}"},
        {"[[links.tables]] appeared before any [[links]]", "[[links.tables]] aparece antes que cualquier [[links]]"},
        {"Unknown TOML array section: [[{}]]", "Sección desconocida en el TOML: [[{}]]"},
        {"Use array-of-tables syntax [[{}]] instead of [{}]", "Escriba la sección como [[{}]] y no como [{}]"},
        {"Expected key = value in TOML line: {}", "Se esperaba clave = valor en la línea del TOML: {}"},
        {"Node property without [[nodes]]", "Propiedad de un nodo fuera de [[nodes]]"},
        {"Link property without [[links]]", "Propiedad de un enlace fuera de [[links]]"},
        {"Table rule property without [[links.tables]]", "Propiedad de una tabla fuera de [[links.tables]]"},
        {"Property '{}' outside recognized section [{}]", "La propiedad '{}' está en una sección desconocida: [{}]"},
        {"general.gc_interval_sec must be >= 1", "general.gc_interval_sec debe ser 1 o mayor"},
        {"general.retention_days must be >= 1", "general.retention_days debe ser 1 o mayor"},
        {"general.max_offline_days must be >= 1", "general.max_offline_days debe ser 1 o mayor"},
        {"general.clock_warn_sec must be >= 1 and not greater than general.clock_max_sec",
         "general.clock_warn_sec debe ser 1 o mayor y no puede superar a general.clock_max_sec"},
        {"web.port must be in range 0..65535", "web.port debe estar entre 0 y 65535"},
        {"web.language must be one of: auto, en, es", "web.language debe ser auto, en o es"},
        {"web.auth_token is required when web.host ('{}') is non-loopback",
         "web.auth_token es obligatorio cuando web.host ('{}') acepta conexiones de otros equipos"},
        {"web.public_url must be like https://panel.example.com, without a path",
         "web.public_url debe tener la forma https://panel.example.com, sin ruta"},
        {"web.auth_token is required with web.public_url", "web.auth_token es obligatorio cuando se define web.public_url"},
        {"logging.max_file_mb must be > 0", "logging.max_file_mb debe ser mayor que 0"},
        {"logging.max_files must be > 0", "logging.max_files debe ser mayor que 0"},
        {"A [[nodes]] entry is missing 'id'", "A una entrada [[nodes]] le falta 'id'"},
        {"Node id '{}' exceeds the 32-character limit", "El id de nodo '{}' supera los 32 caracteres"},
        {"Duplicate node id: '{}'", "Id de nodo repetido: '{}'"},
        {"Node '{}' is missing 'database'", "Al nodo '{}' le falta 'database'"},
        {"Node '{}' wire_crypt cannot contain CR or LF characters", "wire_crypt del nodo '{}' no puede contener saltos de línea"},
        {"Node '{}' auth_client cannot contain CR or LF characters", "auth_client del nodo '{}' no puede contener saltos de línea"},
        {"A [[links]] entry is missing 'id'", "A una entrada [[links]] le falta 'id'"},
        {"Link id '{}' exceeds the 64-character limit", "El id de enlace '{}' supera los 64 caracteres"},
        {"Duplicate link id: '{}'", "Id de enlace repetido: '{}'"},
        {"Link '{}' references unknown source node '{}'", "El enlace '{}' usa como origen un nodo que no existe: '{}'"},
        {"Link '{}' references unknown target node '{}'", "El enlace '{}' usa como destino un nodo que no existe: '{}'"},
        {"Link '{}' source and target must be different nodes", "El origen y el destino del enlace '{}' deben ser nodos distintos"},
        {"Link '{}' poll_interval_ms must be > 0", "poll_interval_ms del enlace '{}' debe ser mayor que 0"},
        {"Link '{}' batch_size must be > 0", "batch_size del enlace '{}' debe ser mayor que 0"},
        {"Link '{}' fk_max_depth must be >= 0", "fk_max_depth del enlace '{}' no puede ser negativo"},
        {"There is more than one enabled link from '{}' to '{}'", "Hay más de un enlace habilitado de '{}' a '{}'"},
        {"Links '{}' and '{}' are both one_way: only one of them can send each table",
         "Los enlaces '{}' y '{}' son ambos one_way: solo uno de ellos puede enviar cada tabla"},
        {"Links '{}' and '{}' contradict each other on initial_sync: leave 'ask' in the one that does not decide",
         "Los enlaces '{}' y '{}' se contradicen en initial_sync: deje 'ask' en el que no decide"},
        {"Table {} is one_way in both directions: links '{}' and '{}'",
         "La tabla {} es one_way en ambos sentidos: enlaces '{}' y '{}'"},
        {"Invalid conflict policy '{}' (expected: newest, one_way, manual)",
         "Política de conflictos no válida: '{}' (valores admitidos: newest, one_way, manual)"},
        {"Invalid initial_sync '{}' (expected: ask, replica, merge)", "initial_sync no válido: '{}' (valores admitidos: ask, replica, merge)"},
        {"Cannot open configuration file: {}", "No se puede abrir el archivo de configuración: {}"},
        {"Cannot create temporary configuration file '{}' (Win32 error {})",
         "No se puede crear el archivo temporal de configuración '{}' (error {} de Windows)"},
        {"Cannot create temporary configuration file '{}': {}", "No se puede crear el archivo temporal de configuración '{}': {}"},
        {"Failed to allocate unique temporary configuration file for '{}'",
         "No se encontró un nombre libre para el archivo temporal de '{}'"},
        {"Failed writing temporary configuration file '{}' (Win32 error {})",
         "No se pudo escribir el archivo temporal de configuración '{}' (error {} de Windows)"},
        {"Failed writing temporary configuration file '{}': {}", "No se pudo escribir el archivo temporal de configuración '{}': {}"},
        {"Failed flushing temporary configuration file '{}' (Win32 error {})",
         "No se pudo guardar en disco el archivo temporal de configuración '{}' (error {} de Windows)"},
        {"Failed syncing temporary configuration file '{}': {}",
         "No se pudo guardar en disco el archivo temporal de configuración '{}': {}"},
        {"Failed closing temporary configuration file '{}': {}", "No se pudo cerrar el archivo temporal de configuración '{}': {}"},
        {"Cannot set 0600 permissions on temporary configuration file '{}': {}",
         "No se pueden asignar permisos 0600 al archivo temporal de configuración '{}': {}"},
        {"Cannot replace configuration file '{}' (Win32 error {})",
         "No se puede reemplazar el archivo de configuración '{}' (error {} de Windows)"},
        {"Cannot replace configuration file '{}': {}", "No se puede reemplazar el archivo de configuración '{}': {}"},

        // --- JSON
        {"Unexpected trailing characters in JSON at pos {}", "Sobran caracteres en el JSON, en la posición {}"},
        {"JSON maximum nesting depth exceeded", "El JSON tiene demasiados niveles"},
        {"Unexpected end of JSON", "El JSON está incompleto"},
        {"Unexpected JSON token '{}' at pos {}", "Carácter inesperado en el JSON: '{}', en la posición {}"},
        {"Expected '{}' in JSON", "Se esperaba '{}' en el JSON"},
        {"Invalid \\uXXXX escape in JSON", "Secuencia \\uXXXX no válida en el JSON"},
        {"Expected '\"'", "Se esperaba '\"'"},
        {"Invalid escape \\{}", "Secuencia de escape no válida: \\{}"},
        {"Unescaped control character in JSON string", "Carácter de control sin escapar en un texto del JSON"},
        {"Unterminated JSON string", "Texto sin terminar en el JSON"},
        {"Expected ',' or ']' in JSON array", "Se esperaba ',' o ']' en una lista del JSON"},
        {"Expected ':' in JSON object", "Se esperaba ':' en un objeto del JSON"},
        {"Expected ',' or '}' in JSON object", "Se esperaba ',' o '}' en un objeto del JSON"},
        {"JsonValue is not a string", "El valor del JSON no es un texto"},
        {"JsonValue is not an array", "El valor del JSON no es una lista"},
        {"JsonValue is not an object", "El valor del JSON no es un objeto"},

        // --- tables that do not replicate
        {"it does not exist", "no existe"},
        {"it does not exist in the target", "no existe en el destino"},
        {"it has no primary key", "no tiene clave primaria"},
        {"the key column {} is missing", "falta la columna de clave {}"},
        {"the key column {} accepts nulls", "la columna de clave {} admite nulos"},
        {"the type of the key column {} cannot identify rows", "el tipo de la columna de clave {} no puede identificar filas"},
        {"the key column {} ignores accents, and it was not possible to know which ones",
         "la columna de clave {} no distingue acentos, y no se pudo determinar cuáles"},
        {"no unique index ensures that the key columns are not repeated",
         "ningún índice único garantiza que las columnas de clave no se repitan"},
        {"the key may take {} bytes, and the page size of the database allows {}",
         "la clave puede ocupar {} bytes, y el tamaño de página de la base de datos admite {}"},
        {"two links identify it with different columns", "dos enlaces la identifican con columnas distintas"},
        {"only one of the nodes tells upper case or accents apart in its key",
         "solo uno de los nodos distingue mayúsculas o acentos en su clave"},
        {"the capture is not installed in the source", "la captura no está instalada en el origen"},
        {"the capture is not installed in the target", "la captura no está instalada en el destino"},
        {"the definition of its key changed: run petrelmesh init-db again",
         "cambió la definición de su clave: ejecute petrelmesh init-db otra vez"},
        {"Table {} does not have the key column {}", "La tabla {} no tiene la columna de clave {}"},
        {"Too many tables to replicate", "Hay demasiadas tablas para replicar"},

        // --- nodes, links and conflicts
        {"Unknown node: {}", "Nodo desconocido: {}"},
        {"Unknown link: {}", "Enlace desconocido: {}"},
        {"Node {} is not prepared to replicate. Run: petrelmesh init-db", "El nodo {} no está preparado para replicar. Ejecute: petrelmesh init-db"},
        {"Node {} is not prepared to replicate. Run: petrelmesh init-db --node {}",
         "El nodo {} no está preparado para replicar. Ejecute: petrelmesh init-db --node {}"},
        {"The node is not prepared to replicate. Run: petrelmesh init-db --node {}",
         "El nodo no está preparado para replicar. Ejecute: petrelmesh init-db --node {}"},
        {"The row of REPL_NODE is missing. Run: petrelmesh init-db", "Falta la fila de REPL_NODE. Ejecute: petrelmesh init-db"},
        {"The database was prepared by a newer version of PetrelMesh; update this program",
         "La base de datos fue preparada por una versión más nueva de PetrelMesh; actualice este programa"},
        {"Another PetrelMesh attends these nodes: {}", "Otro PetrelMesh atiende estos nodos: {}"},
        {"The target is too busy to apply the batch; it will be tried again",
         "El destino está demasiado ocupado para aplicar el lote; se volverá a intentar"},
        {"The nodes are being reconciled; the batch will be repeated later", "Los nodos se están conciliando; el lote se repetirá después"},
        {"Some rows are in use and the changes made before the restore cannot be numbered; it will be tried again",
         "Hay filas en uso y no se pueden numerar los cambios anteriores a la restauración; se volverá a intentar"},
        {"The clock of the server differs {} s from this computer's (maximum {}): no changes are sent until it is corrected, "
         "because it decides which edit stays",
         "El reloj del servidor difiere {} s del de este equipo (máximo: {}): no se envían cambios hasta que se corrija, "
         "porque determina qué modificación prevalece"},
        {"The clock of a server differs {} s from this computer's: the nodes will be reconciled when it is corrected",
         "El reloj de un servidor difiere {} s del de este equipo: los nodos se conciliarán cuando se corrija"},
        {"The reconciliation was interrupted; it will start again", "La conciliación se interrumpió; volverá a empezar"},
        {"{} rows differ between {} and {}, and no version tells which one is right. Choose with: petrelmesh sync --link {} --mode "
         "replica (in those rows {} is right) or --mode merge (keeps the rows of both)",
         "{} filas difieren entre {} y {}, y ninguna versión indica cuál es la correcta. Elija con: petrelmesh sync --link {} --mode "
         "replica (en esas filas prevalece {}) o --mode merge (conserva las filas de ambos)"},
        {"Table {} rejects too many rows: {}", "La tabla {} rechaza demasiadas filas: {}"},
        {"Invalid key", "Clave no válida"},
        {"Conflict {} does not exist in node {}", "El conflicto {} no existe en el nodo {}"},
        {"Table {} no longer replicates in node {}", "La tabla {} ya no se replica en el nodo {}"},
        {"Unreadable date or time in the conflict: {}", "Fecha u hora ilegible en el conflicto: {}"},
        {"Table '{}' does not exist in the source, or the link does not replicate it",
         "La tabla '{}' no existe en el origen, o el enlace no la replica"},
        {"Table {} cannot be compared: {}", "La tabla {} no se puede comparar: {}"},
        {"Configured source table '{}' not found on source node for link '{}'",
         "La tabla de origen '{}' no existe en el nodo de origen del enlace '{}'"},
        {"Configured target table '{}' (mapped from '{}') not found on destination for link '{}'",
         "La tabla de destino '{}' (que corresponde a '{}') no existe en el destino del enlace '{}'"},
        {"Configured table '{}' has no primary key on source for link '{}'",
         "La tabla '{}' no tiene clave primaria en el origen del enlace '{}'"},
        {"Mapped PK column '{}.{}' not found on destination for link '{}'",
         "La columna de clave '{}.{}' no existe en el destino del enlace '{}'"},
        {"Configured table '{}' has no matching selectable columns on destination '{}' for link '{}'",
         "La tabla '{}' no tiene columnas en común con la tabla de destino '{}' en el enlace '{}'"},
        {"Unsupported trigger type {} on trigger '{}'", "Tipo de trigger no admitido ({}) en '{}'"},
        {"Cannot find BEGIN keyword in trigger '{}'", "No se encontró BEGIN en el trigger '{}'"},

        // --- Firebird
        {"No transaction for: {}", "No hay una transacción abierta para: {}"},
        {"DPB config option wire_crypt/auth_client cannot contain CR or LF", "wire_crypt y auth_client no pueden contener saltos de línea"},
        {"Not connected to Firebird database", "No hay conexión con la base de datos"},
        {"drop_database: not connected", "drop_database: no hay conexión"},
        {"start_snapshot: not connected", "start_snapshot: no hay conexión"},
        {"start_snapshot_nowait: not connected", "start_snapshot_nowait: no hay conexión"},
        {"fb_get_master_interface returned null from: {}", "fb_get_master_interface devolvió un valor nulo en: {}"},
        {"Failed to load Firebird client library. Tried: {}", "No se pudo cargar la biblioteca cliente de Firebird. Se intentó con: {}"},

        // --- values
        {"cannot convert an INT128 value", "no se puede convertir un valor INT128"},
        {"cannot convert a DECFLOAT value", "no se puede convertir un valor DECFLOAT"},
        {"Value too long for destination {}({} bytes): {} bytes would be truncated",
         "El valor no cabe en el destino, {}({} bytes): ocupa {} bytes"},
        {"Empty integer/numeric value", "Valor numérico vacío"},
        {"Invalid integer literal: '{}'", "Número entero no válido: '{}'"},
        {"NUMERIC scale exceeds 18: {}", "La escala del NUMERIC supera 18: {}"},
        {"Invalid NUMERIC literal (multiple decimal points): '{}'", "NUMERIC no válido (tiene más de un punto decimal): '{}'"},
        {"Invalid character in NUMERIC literal: '{}'", "Carácter no válido en un NUMERIC: '{}'"},
        {"NUMERIC literal has no digits: '{}'", "El NUMERIC no tiene dígitos: '{}'"},
        {"NUMERIC precision loss for literal '{}' at scale {}", "El NUMERIC '{}' perdería decimales con escala {}"},
        {"NUMERIC integer overflow for literal: '{}'", "El NUMERIC está fuera de rango: '{}'"},
        {"NUMERIC scaled overflow for literal: '{}'", "El NUMERIC está fuera de rango con su escala: '{}'"},
        {"NUMERIC overflow for literal: '{}'", "El NUMERIC excede el rango admitido: '{}'"},
        {"Invalid DATE literal: {}", "Fecha no válida: {}"},
        {"Invalid TIME literal: {}", "Hora no válida: {}"},
        {"Unsupported Firebird SQL type: {}", "Tipo de datos de Firebird no admitido: {}"},
        {"Unsupported destination Firebird SQL type: {}", "Tipo de datos de Firebird no admitido en el destino: {}"},
        {"Unsupported PK parameter SQL type: {}", "Tipo de datos no admitido en una clave: {}"},
        {"NUMERIC rescale overflow", "El NUMERIC queda fuera de rango al cambiar de escala"},
        {"NUMERIC rescale overflow converting value", "El NUMERIC queda fuera de rango al convertirlo a otra escala"},
        {"NUMERIC rescale precision loss", "El NUMERIC perdería decimales al cambiar de escala"},
        {"NUMERIC precision loss: destination scale {} is smaller than source scale {}",
         "El NUMERIC perdería decimales: la escala del destino ({}) es menor que la del origen ({})"},
        {"Incompatible column conversion from {} to {}", "No se puede convertir la columna de {} a {}"},
        {"Integer overflow converting value to SMALLINT: {}", "El valor no cabe en un SMALLINT: {}"},
        {"Integer overflow converting value to INTEGER: {}", "El valor no cabe en un INTEGER: {}"},
        {"SQL_SHORT overflow for value '{}'", "El valor '{}' no cabe en un SMALLINT"},
        {"SQL_LONG overflow for value '{}'", "El valor '{}' no cabe en un INTEGER"},
        {"Invalid boolean text value: '{}'", "Texto no válido para un BOOLEAN: '{}'"},
        {"Invalid boolean parameter value: '{}'", "Valor no válido para un BOOLEAN: '{}'"},
        {"PK_JSON is not a JSON object: {}", "La clave no es un objeto JSON: {}"},
        {"PK_JSON missing column '{}' in: {}", "Falta la columna '{}' en la clave: {}"},

        // --- Windows service
        {"Windows Service installation is only supported on Windows (use systemd on Linux).",
         "El servicio de Windows solo se puede instalar en Windows (en Linux, use systemd)."},
        {"Windows Service uninstall is only supported on Windows.", "El servicio de Windows solo se puede desinstalar en Windows."},
        {"Windows Service start is only supported on Windows.", "El servicio de Windows solo se puede iniciar en Windows."},
        {"Windows Service stop is only supported on Windows.", "El servicio de Windows solo se puede detener en Windows."},

        // --- web panel and API
        {"Every node requires a non-empty 'id'", "Todos los nodos necesitan un 'id'"},
        {"Node '{}' requires a non-empty 'database'", "El nodo '{}' necesita 'database'"},
        {"Every link requires a non-empty 'id'", "Todos los enlaces necesitan un 'id'"},
        {"Link '{}' references unknown source '{}'", "El enlace '{}' usa un origen que no existe: '{}'"},
        {"Link '{}' references unknown target '{}'", "El enlace '{}' usa un destino que no existe: '{}'"},
        {"Configured web.auth_token resolved to an empty secret; refusing to start HTTP server without authentication",
         "web.auth_token está configurado, pero su valor resultó vacío; el panel web no se inicia sin autenticación"},
        {"web.auth_token is required when web.host ('{}') is non-loopback; refusing to start HTTP server without authentication",
         "web.auth_token es obligatorio cuando web.host ('{}') acepta conexiones de otros equipos; el panel web no se inicia sin autenticación"},
        {"Failed to create HTTP listen socket", "No se pudo crear el socket del panel web"},
        {"Invalid web.host IPv4 address: {}", "web.host no es una dirección IPv4 válida: {}"},
        {"Failed to bind HTTP server on {}:{}", "El panel web no pudo abrir {}:{}; puede haber otro programa que use ese puerto"},
        {"Failed to listen on HTTP socket", "El panel web no pudo escuchar conexiones"},
        {"Malformed Content-Length, Host, or Transfer-Encoding header", "Encabezado Content-Length, Host o Transfer-Encoding mal formado"},
        {"Payload too large", "La solicitud es demasiado grande"},
        {"Missing Host header", "Falta el encabezado Host"},
        {"Invalid Host header", "Encabezado Host no válido"},
        {"Cross-site request blocked", "Solicitud bloqueada: proviene de otro sitio"},
        {"Cross-origin request blocked", "Solicitud bloqueada: proviene de otro origen"},
        {"Cross-origin referer blocked", "Solicitud bloqueada: su referer es de otro origen"},
        {"Invalid request path", "Ruta no válida"},
        {"Authentication misconfigured: web.auth_token resolved to empty", "Autenticación mal configurada: el valor de web.auth_token resultó vacío"},
        {"Unauthorized", "No autorizado"},
        {"Busy", "Ocupado"},
        {"Not found", "No encontrado"},
        {"Unknown conflict action", "Acción desconocida para un conflicto"},
        {"Unknown link action", "Acción desconocida para un enlace"},
        {"Unknown node or missing database: {}", "Nodo desconocido o sin base de datos: {}"},
        {"Node '{}' must be saved in configuration before running '{}'", "Guarde el nodo '{}' en la configuración antes de ejecutar '{}'"},
        {"the guard cannot be added: BEGIN was not found", "no se puede agregar la condición: no se encontró BEGIN"},

        // --- command line
        {"Multi-master replicator for Firebird 3, 4 and 5", "Replicador multimaestro para Firebird 3, 4 y 5"},
        {"Usage:", "Uso:"},
        {"Unknown command: {}", "Comando desconocido: {}"},
        {"{} cannot be negative", "{} no puede ser negativo"},
        {"--digest must be auto, server or client", "--digest debe ser auto, server o client"},
        {"Done.", "Listo."},
        {"Preparing node {} ({})...", "Preparando el nodo {} ({})..."},
        {"Firebird {}. Tables that replicate: {}.", "Firebird {}. Tablas que se replican: {}."},
        {"WARNING: {} table(s) do NOT replicate:", "ATENCIÓN: {} tabla(s) NO se replican:"},
        {"A table needs a primary key, or its unique columns declared in pk_columns.",
         "Una tabla necesita una clave primaria, o que se declaren sus columnas únicas en pk_columns."},
        {"If it does not have to replicate, add it to exclude_tables and this warning disappears.",
         "Si no es necesario replicarla, agréguela a exclude_tables y esta advertencia desaparecerá."},
        {"WARNING: the permissions of {}, the user that replicates, could not be checked in node {}:",
         "ATENCIÓN: no se pudieron comprobar los permisos de {}, el usuario de replicación, en el nodo {}:"},
        {"WARNING: in node {}, user {} lacks permissions on {} table(s).", "ATENCIÓN: en el nodo {}, al usuario {} le faltan permisos en {} tabla(s)."},
        {"The changes of those tables wait until it has them. An administrator of that database can grant them with:",
         "Los cambios de esas tablas quedan en espera hasta que los tenga. Un administrador de esa base de datos puede otorgarlos con:"},
        {"Then run this command again, because another permission may be missing.",
         "Después ejecute este comando otra vez, porque puede faltar algún otro permiso."},
        {"WARNING: {} trigger(s) modify the row that is being written.", "ATENCIÓN: {} trigger(s) modifican la fila que se está escribiendo."},
        {"If they also do it with the rows that come from another node, the nodes end up different and nobody notices:",
         "Si también lo hacen con las filas que llegan de otro nodo, los nodos quedan distintos sin que nadie lo advierta:"},
        {"{} (table {}): it updates its own table", "{} (tabla {}): actualiza su propia tabla"},
        {"{} (table {}): it changes {}", "{} (tabla {}): modifica {}"},
        {"For them not to act on what PetrelMesh writes, their body has to begin with:",
         "Para que no actúen sobre lo que escribe PetrelMesh, su cuerpo debe comenzar con:"},
        {"audit-triggers --patch adds it to all the triggers of the application; review them first with audit-triggers.",
         "audit-triggers --patch lo agrega a todos los triggers de la aplicación; revíselos antes con audit-triggers."},
        {"WARNING: the capture changed while {} connection(s) were open.", "ATENCIÓN: la captura cambió mientras había {} conexión(es) abierta(s)."},
        {"What those programs write with statements that they had already prepared does NOT replicate until they connect again.",
         "Lo que esos programas escriban con sentencias ya preparadas NO se replica hasta que vuelvan a conectarse."},
        {"Restart them before starting the links:", "Reinícielos antes de iniciar los enlaces:"},
        {"Checking the triggers of the application in node {}...", "Revisando los triggers de la aplicación en el nodo {}..."},
        {"NO GUARD", "SIN CONDICIÓN"},
        {"ERROR: the guard cannot be added automatically to {}.{}", "ERROR: no se puede agregar automáticamente la condición a {}.{}"},
        {"ERROR: the guard could not be added to {}.{}: {}", "ERROR: no se pudo agregar la condición a {}.{}: {}"},
        {"Guard PETRELMESH_ACTIVE added.", "Se agregó la condición PETRELMESH_ACTIVE."},
        {"All the triggers of the application have the guard.", "Todos los triggers de la aplicación tienen la condición."},
        {"Checking the sequences in node {}...", "Revisando las secuencias en el nodo {}..."},
        {"It has no sequences.", "No tiene secuencias."},
        {"value", "valor"},
        {"increment", "incremento"},
        {"WARNING: two nodes may generate the same value; use INCREMENT BY with the number of nodes, or ranges",
         "ATENCIÓN: dos nodos pueden generar el mismo valor; use INCREMENT BY con la cantidad de nodos, o rangos"},
        {"Requested. Link {} reconciles its two nodes as soon as the service attends it; see the progress with:",
         "Solicitud registrada. El enlace {} conciliará sus dos nodos en cuanto el servicio lo atienda; consulte el avance con:"},
        {"since {}, {} attempt(s)", "desde {}, {} intento(s)"},
        {"the row was in use", "la fila estaba en uso"},
        {"There are no rows waiting to be applied.", "No hay filas pendientes de aplicar."},
        {"They will be tried again now.", "Se volverán a intentar ahora."},
        {"TO REVIEW", "A REVISAR"},
        {"resolved", "resuelto"},
        {"another node", "otro nodo"},
        {"a deletion", "una eliminación"},
        {"the edit of {} stayed ({}); the one of {} was stored ({}): {}",
         "prevaleció la modificación de {} ({}); se guardó la de {} ({}): {}"},
        {"There were no conflicts.", "No hubo conflictos."},
        {"There are no conflicts to review (--all shows all of them).", "No hay conflictos por revisar (--all los muestra todos)."},
        {"Unknown link, or one of its nodes does not exist: {}", "Enlace desconocido, o uno de sus nodos no existe: {}"},
        {"Comparing {} (FB {}) with {} (FB {}), link {}. Nothing is modified.",
         "Comparando {} (FB {}) con {} (FB {}), enlace {}. No se modifica nada."},
        {"NOT COMPARED: {}", "NO COMPARADA: {}"},
        {"equal", "igual"},
        {"AT LEAST {} DIFFERENCE(S)", "AL MENOS {} DIFERENCIA(S)"},
        {"{} DIFFERENCE(S)", "{} DIFERENCIA(S)"},
        {"{} were on their way and have arrived", "{} estaban en camino y ya llegaron"},
        {"{} repeated key(s) not compared", "{} clave(s) repetida(s) sin comparar"},
        {"columns that the link does not replicate:", "columnas que el enlace no replica:"},
        {"only in {}", "solo en {}"},
        {"different in", "difiere en"},
        {"(it was being modified: not conclusive)", "(se estaba modificando: no es concluyente)"},
        {"... and {} more (--limit)", "... y {} más (--limit)"},
        {"Equal tables: {}. With differences: {}. Not compared: {}.", "Tablas iguales: {}. Con diferencias: {}. No comparadas: {}."},
        {"Link {} has {} row(s) to send and {} not applied: some of the differences may be just delay.",
         "El enlace {} tiene {} fila(s) por enviar y {} sin aplicar: algunas diferencias pueden ser solo demora."},
        {"disabled", "deshabilitado"},
        {"not prepared: run petrelmesh init-db", "sin preparar: ejecute petrelmesh init-db"},
        {"WAITS FOR A DECISION", "ESPERA UNA DECISIÓN"},
        {"reconciled", "conciliado"},
        {"not reconciled yet", "sin conciliar"},
        {"to send: {}  not applied: {}", "por enviar: {}  sin aplicar: {}"},
        {"({} with an error)", "({} con error)"},
        {"conflicts to review: {}", "conflictos por revisar: {}"},
        {"Attended by {}; last signal: {}", "Lo atiende {}; última señal: {}"},
        {"No process attends it", "Ningún proceso lo atiende"},
        {"Reconciles the two nodes of the link again. Without --mode it does what initial_sync says.",
         "Vuelve a conciliar los dos nodos del enlace. Sin --mode, hace lo que indica initial_sync."},
        {"where they differ the source is right, also if the row is only in the target",
         "donde difieren prevalece el origen, incluso si la fila solo está en el destino"},
        {"the rows that only one of them has are kept; if they differ, the one of the source is right",
         "se conservan las filas que tiene uno solo; si difieren, prevalece la del origen"},
        {"accepts what stayed", "acepta la modificación que prevaleció"},
        {"writes the edit that lost again, as a new edit of that node",
         "vuelve a escribir la modificación descartada, como una modificación nueva de ese nodo"},
        {"different rows to list for each table", "filas distintas que se listan por tabla"},
        {"differences after which the search stops in a table", "diferencias tras las cuales se deja de buscar en una tabla"},
        {"seconds before looking again at what is different (0 = do not look again)",
         "segundos antes de volver a comprobar lo que difiere (0 = no volver a comprobar)"},
        {"where the digests are computed: server avoids sending rows through the network, but loads the servers more",
         "dónde se calculan los resúmenes: server evita enviar filas por la red, pero carga más los servidores"},
        {"Service '{}' installed.", "Servicio '{}' instalado."},
        {"Service '{}' uninstalled.", "Servicio '{}' desinstalado."},
        {"Service '{}' started.", "Servicio '{}' iniciado."},
        {"Service '{}' stopped.", "Servicio '{}' detenido."},
        {"The service could not be installed: {}", "No se pudo instalar el servicio: {}"},
        {"The service could not be uninstalled: {}", "No se pudo desinstalar el servicio: {}"},
        {"The service could not be started: {}", "No se pudo iniciar el servicio: {}"},
        {"The service could not be stopped: {}", "No se pudo detener el servicio: {}"},
        {"Notice: it runs as LocalSystem. Better: --account localservice, which needs to be able to write in the folders of the "
         "configuration and the log.",
         "Aviso: se ejecuta como LocalSystem. Se recomienda --account localservice, que debe poder escribir en las carpetas de la "
         "configuración y del log."},
    };
    return messages;
}

} // namespace petrelmesh
