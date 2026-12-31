#pragma once

namespace petrelmesh {

inline constexpr const char* DASHBOARD_HTML =
R"HTML(<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>PetrelMesh — Firebird Monitor &amp; Configurator</title>
<link rel="icon" type="image/svg+xml" href="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 64 64'%3E%3Crect x='2' y='2' width='60' height='60' rx='14' fill='%23ffffff' stroke='%23cbd5e1' stroke-width='2'/%3E%3Cpath d='M32 14 L28.5 20 L27.8 25 L17.6 19.2 L11.8 25.6 L6.7 36.5 L18.2 31.7 L26.6 35.2 L28.5 42.6 L25.9 51.2 L32 54.4 L38.1 51.2 L35.5 42.6 L37.4 35.2 L45.8 31.7 L57.3 36.5 L52.2 25.6 L46.4 19.2 L36.2 25 L35.5 20 Z' fill='%230e263d'/%3E%3Ccircle cx='32' cy='9.6' r='3.6' fill='%23e85d1a'/%3E%3C/svg%3E">
<style>
  :root {
    --bg: #0b1c2e;
    --card: #112940;
    --card2: #0e2236;
    --border: #1f4060;
    --text: #f1f5f9;
    --muted: #94a3b8;
    --ok: #22c55e;
    --warn: #f59e0b;
    --err: #ef4444;
    --accent: #e85d1a;
  }
  * { box-sizing: border-box; }
  body {
    margin: 0; font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", Roboto, sans-serif;
    background: var(--bg); color: var(--text); padding: 18px;
  }
  header {
    display: flex; flex-wrap: wrap; justify-content: space-between; align-items: center;
    gap: 12px; margin-bottom: 14px; padding-bottom: 12px; border-bottom: 1px solid var(--border);
  }
  .brand { display: flex; align-items: center; gap: 12px; }
  .brand svg { width: 40px; height: 40px; flex-shrink: 0; border-radius: 8px; border: 1px solid var(--border); }
  h1 { margin: 0; font-size: 1.35rem; font-weight: 600; }
  .sub { color: var(--muted); font-size: 0.83rem; }
  .controls { display: flex; gap: 8px; align-items: center; flex-wrap: wrap; }
  .lang-switch {
    display: inline-flex; border: 1px solid var(--border); border-radius: 6px; overflow: hidden;
  }
  .lang-switch button {
    border: 0; border-radius: 0; background: var(--card2); color: var(--muted);
    padding: 5px 9px; font-size: 0.76rem; font-weight: 600;
  }
  .lang-switch button.active { background: var(--accent); color: #fff; }
  .tabs { display: flex; gap: 6px; flex-wrap: wrap; margin-bottom: 16px; border-bottom: 1px solid var(--border); padding-bottom: 10px; }
  .tab-btn {
    background: var(--card2); color: var(--muted); border: 1px solid var(--border);
    padding: 7px 14px; border-radius: 6px; cursor: pointer; font-size: 0.85rem; font-weight: 500;
  }
  .tab-btn.active { background: var(--accent); color: #fff; border-color: #fb923c; }
  .tab-pane { display: none; }
  .tab-pane.active { display: block; }
  button {
    background: #1b3b5a; color: var(--text); border: 1px solid #2c557d;
    padding: 6px 12px; border-radius: 6px; cursor: pointer; font-size: 0.82rem;
  }
  button:hover { background: #244b72; }
  button.primary { background: #c24912; border-color: #e85d1a; color: #fff; }
  button.primary:hover { background: #9a390d; }
  button.danger { background: #991b1b; border-color: #dc2626; color: #fff; }
  button.sm { padding: 4px 8px; font-size: 0.76rem; }
  .grid {
    display: grid; grid-template-columns: repeat(auto-fit, minmax(165px, 1fr));
    gap: 12px; margin-bottom: 18px;
  }
  .kpi { background: var(--card); border: 1px solid var(--border); border-radius: 8px; padding: 13px; }
  .kpi .lbl { color: var(--muted); font-size: 0.76rem; text-transform: uppercase; letter-spacing: 0.04em; }
  .kpi .val { font-size: 1.5rem; font-weight: 700; margin-top: 4px; }
  .panel {
    background: var(--card); border: 1px solid var(--border); border-radius: 8px;
    padding: 15px; margin-bottom: 16px; overflow-x: auto;
  }
  .panel h2, .panel h3 { margin: 0 0 12px 0; font-size: 1.02rem; }
  .row-between { display: flex; justify-content: space-between; align-items: center; gap: 10px; flex-wrap: wrap; margin-bottom: 10px; }
  .form-grid {
    display: grid; grid-template-columns: repeat(auto-fit, minmax(210px, 1fr));
    gap: 10px; margin-bottom: 12px;
  }
  label.fld { display: flex; flex-direction: column; gap: 4px; font-size: 0.78rem; color: var(--muted); }
  input, select, textarea {
    background: #091522; color: var(--text); border: 1px solid var(--border);
    border-radius: 5px; padding: 6px 8px; font-size: 0.83rem; font-family: inherit;
  }
  input[type="checkbox"] { width: auto; accent-color: var(--accent); }
  .chk-line { display: flex; align-items: center; gap: 6px; font-size: 0.83rem; color: var(--text); margin-top: 18px; }
  table { width: 100%; border-collapse: collapse; font-size: 0.83rem; }
  th, td { padding: 8px 9px; text-align: left; border-bottom: 1px solid var(--border); white-space: nowrap; }
  th { color: var(--muted); font-weight: 600; font-size: 0.74rem; text-transform: uppercase; }
  td.wrap { white-space: normal; max-width: 320px; word-break: break-word; }
  td.state { white-space: normal; min-width: 170px; }
  .badge { display: inline-block; white-space: nowrap; padding: 2px 8px; border-radius: 999px; font-size: 0.73rem; font-weight: 600; }
  .b-ok { background: rgba(34,197,94,.18); color: #4ade80; }
  .b-warn { background: rgba(245,158,11,.18); color: #fbbf24; }
  .b-err { background: rgba(239,68,68,.18); color: #f87171; }
  .b-muted { background: rgba(148,163,184,.18); color: #cbd5e1; }
  .mono { font-family: ui-monospace, SFMono-Regular, Menlo, Consolas, monospace; font-size: 0.79rem; }
  .tip { cursor: help; text-decoration: underline dotted var(--muted); text-underline-offset: 3px; }
  .toast {
    position: fixed; bottom: 16px; right: 16px; z-index: 99; padding: 10px 16px; border-radius: 8px;
    background: #0f2e47; border: 1px solid var(--accent); color: #fff; font-size: 0.85rem; display: none; max-width: 480px;
  }
  dialog { color: var(--text); max-width: 560px; }
  dialog::backdrop { background: rgba(0,0,0,.55); }
  dialog a { color: #fb923c; overflow-wrap: anywhere; }
  pre.outbox {
    background: #07111b; border: 1px solid var(--border); border-radius: 6px; padding: 10px;
    max-height: 280px; overflow: auto; font-size: 0.78rem; white-space: pre-wrap; margin: 8px 0 0 0;
  }
  .schema-tbl { border: 1px solid var(--border); border-radius: 6px; padding: 10px; margin-bottom: 8px; background: var(--card2); }
  .cols-grid { display: flex; flex-wrap: wrap; gap: 10px; margin-top: 8px; }
  .col-chip { background: #091522; border: 1px solid var(--border); padding: 4px 8px; border-radius: 5px; font-size: 0.77rem; display: flex; align-items: center; gap: 5px; }
</style>
</head>
<body>
<header>
  <div class="brand">
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64" aria-hidden="true">
      <rect width="64" height="64" fill="#0e263d"/>
      <path d="M32 15 L27 24 L18 22 L7 35 L20 31 L27 33 L25 46 L32 49 L39 46 L37 33 L44 31 L57 35 L46 22 L37 24 Z" fill="none" stroke="#ffffff" stroke-width="2.2" stroke-linejoin="round"/>
      <path d="M32 15 L32 49 M27 24 L37 33 M37 24 L27 33 M18 22 L20 31 M46 22 L44 31" stroke="#6488a8" stroke-width="1.2"/>
      <circle cx="32" cy="11.5" r="3" fill="#e85d1a"/>
      <circle cx="7" cy="35" r="2.4" fill="#ffffff"/>
      <circle cx="57" cy="35" r="2.4" fill="#ffffff"/>
      <circle cx="32" cy="49" r="2.4" fill="#ffffff"/>
    </svg>
    <div>
      <h1>PetrelMesh <span id="inst" class="sub"></span></h1>
      <div class="sub" data-i18n="hdr_sub">Replicador multimaestro para Firebird 3 / 4 / 5 · Monitor y configurador</div>
    </div>
  </div>
  <div class="controls">
    <span id="dirty-pill" class="badge b-warn" style="display:none" data-i18n="dirty_pill">Cambios sin guardar</span>
    <div class="lang-switch" role="group" aria-label="Language">
      <button type="button" id="lang-en" onclick="setUiLang('en')">EN</button>
      <button type="button" id="lang-es" onclick="setUiLang('es')">ES</button>
    </div>
    <button class="primary" onclick="saveConfig()" data-i18n="btn_save_reload" data-i18n-title="tip_save_reload">Guardar y recargar el motor</button>
    <button onclick="refreshAll()" data-i18n="btn_refresh" data-i18n-title="tip_refresh">Actualizar</button>
    <button onclick="document.getElementById('about-dlg').showModal()" data-i18n="btn_about">Acerca de</button>
  </div>
</header>

<nav class="tabs">
  <button class="tab-btn active" data-tab="monitor" onclick="switchTab('monitor')" data-i18n="tab_monitor">Monitor</button>
  <button class="tab-btn" data-tab="nodes" onclick="switchTab('nodes')" data-i18n="tab_nodes">Nodos</button>
  <button class="tab-btn" data-tab="links" onclick="switchTab('links')" data-i18n="tab_links">Enlaces y tablas</button>
  <button class="tab-btn" data-tab="settings" onclick="switchTab('settings')" data-i18n="tab_settings">Configuración general</button>
  <button class="tab-btn" data-tab="logs" onclick="switchTab('logs')" data-i18n="tab_logs">Log en tiempo real</button>
</nav>

<section id="tab-monitor" class="tab-pane active">
  <div class="grid">
    <div class="kpi"><div class="lbl" data-i18n="kpi_active">Enlaces activos</div><div class="val" id="k-active">-</div></div>
    <div class="kpi"><div class="lbl tip" data-i18n="kpi_pending" data-i18n-title="tip_pending">Por enviar</div><div class="val" id="k-pending">-</div></div>
    <div class="kpi"><div class="lbl tip" data-i18n="kpi_applied" data-i18n-title="tip_applied">Filas aplicadas</div><div class="val" id="k-applied">-</div></div>
    <div class="kpi"><div class="lbl tip" data-i18n="kpi_owed" data-i18n-title="tip_owed">Sin aplicar</div><div class="val" id="k-owed">-</div></div>
    <div class="kpi"><div class="lbl tip" data-i18n="kpi_conf" data-i18n-title="tip_conf">Conflictos por revisar</div><div class="val" id="k-conf">-</div></div>
  </div>

  <div class="panel">
    <h2 data-i18n="sec_links_title">Enlaces de replicación</h2>
    <table>
      <thead>
        <tr>
          <th data-i18n="th_link">Enlace</th><th data-i18n="th_src_dst">Origen → Destino</th><th data-i18n="th_engines">Motores</th><th data-i18n="th_state">Estado</th>
          <th class="tip" data-i18n="kpi_pending" data-i18n-title="tip_pending">Por enviar</th><th class="tip" data-i18n="kpi_owed" data-i18n-title="tip_owed">Sin aplicar</th>
          <th class="tip" data-i18n="th_applied" data-i18n-title="tip_applied">Aplicadas</th><th data-i18n="th_conflicts">Conflictos</th><th class="tip" data-i18n="th_cycle" data-i18n-title="tip_cycle">Ciclo</th><th data-i18n="th_error">Error</th><th data-i18n="th_actions">Acciones</th>
        </tr>
      </thead>
      <tbody id="links-body"></tbody>
    </table>
  </div>

  <div class="panel">
    <h2 data-i18n="sec_nodes_title">Nodos</h2>
    <table>
      <thead><tr><th data-i18n="th_node">Nodo</th><th data-i18n="th_engine">Motor</th><th data-i18n="th_state">Estado</th><th class="tip" data-i18n="th_clock" data-i18n-title="tip_clock">Reloj</th><th class="tip" data-i18n="th_notice" data-i18n-title="tip_events">Detección de cambios</th><th data-i18n="th_error">Error</th></tr></thead>
      <tbody id="nodes-body"></tbody>
    </table>
  </div>

  <div class="panel">
    <div class="row-between">
      <h2 class="tip" data-i18n="sec_owed_title" data-i18n-title="tip_owed">Filas sin aplicar</h2>
      <button class="sm" id="owed-all" data-action="owed-all" data-i18n="btn_retry_all" style="display:none">Reintentar todas</button>
    </div>
    <table>
      <thead><tr><th data-i18n="th_node">Nodo</th><th data-i18n="th_link">Enlace</th><th data-i18n="th_table">Tabla</th><th data-i18n="th_pk">Clave</th><th data-i18n="th_reason">Motivo</th><th data-i18n="th_retries">Reintentos</th><th data-i18n="th_since">Desde</th><th data-i18n="th_next">Próximo intento</th><th data-i18n="th_actions">Acciones</th></tr></thead>
      <tbody id="owed-body"></tbody>
    </table>
  </div>

  <div class="panel">
    <h2 class="tip" style="display:inline-block" data-i18n="sec_conf_title" data-i18n-title="tip_conf">Conflictos</h2>
    <table>
      <thead><tr><th data-i18n="th_node">Nodo</th><th data-i18n="th_table">Tabla</th><th data-i18n="th_pk">Clave</th><th data-i18n="th_winner">Prevaleció</th><th data-i18n="th_lost">Se guardó aparte</th><th data-i18n="th_state">Estado</th><th data-i18n="th_actions">Acciones</th></tr></thead>
      <tbody id="conf-body"></tbody>
    </table>
  </div>
</section>
)HTML"

R"HTML(
<section id="tab-nodes" class="tab-pane">
  <div class="panel">
    <div class="row-between">
      <h2 data-i18n="nodes_title">Nodos Firebird configurados</h2>
      <button class="primary" onclick="newNodeForm()" data-i18n="btn_new_node">+ Nuevo nodo</button>
    </div>
    <table>
      <thead><tr><th data-i18n="th_id">ID</th><th data-i18n="th_db">Base de datos</th><th data-i18n="th_user">Usuario</th><th data-i18n="th_charset">Charset</th><th data-i18n="th_wirecrypt">WireCrypt</th><th data-i18n="th_actions">Acciones</th></tr></thead>
      <tbody id="cfg-nodes-body"></tbody>
    </table>
  </div>

  <div class="panel" id="node-editor" style="display:none">
    <h3 id="node-ed-title">Editar Nodo</h3>
    <div class="form-grid">
      <label class="fld"><span data-i18n="lbl_node_id">ID del nodo</span> <input id="ne-id" data-i18n-ph="ph_node_id" placeholder="Ej.: HQ"></label>
      <label class="fld"><span data-i18n="lbl_node_db">Cadena de conexión (host:ruta)</span> <input id="ne-db" placeholder="server:C:\fbdata\app.fdb"></label>
      <label class="fld"><span data-i18n="lbl_node_user">Usuario de replicación</span> <input id="ne-user" value="REPLIC"></label>
      <label class="fld"><span data-i18n="lbl_node_pwd">Contraseña de replicación</span> <input id="ne-pwd" type="password" data-i18n-ph="ph_keep_pwd" placeholder="(dejar vacío para conservar)"></label>
      <label class="fld"><span data-i18n="lbl_node_suser">Usuario administrador (SYSDBA)</span> <input id="ne-suser" value="SYSDBA"></label>
      <label class="fld"><span data-i18n="lbl_node_spwd">Contraseña del administrador</span> <input id="ne-spwd" type="password" data-i18n-ph="ph_keep_pwd" placeholder="(dejar vacío para conservar)"></label>
      <label class="fld"><span data-i18n="lbl_node_cs">Charset</span> <input id="ne-cs" value="ISO8859_1"></label>
      <label class="fld"><span data-i18n="lbl_node_wc">WireCrypt</span>
        <select id="ne-wc"><option>Enabled</option><option>Legacy</option><option>Required</option></select>
      </label>
      <label class="fld"><span data-i18n="lbl_node_ac">AuthClient</span> <input id="ne-ac" value="Srp256,Srp,Legacy_Auth,Win_Sspi"></label>
    </div>
    <div class="controls">
      <button class="primary" onclick="applyNodeForm()" data-i18n="btn_apply_draft">Aplicar en el borrador</button>
      <button onclick="document.getElementById('node-editor').style.display='none'" data-i18n="btn_cancel">Cancelar</button>
    </div>
  </div>

  <div class="panel">
    <h3 data-i18n="node_out_title">Resultado de la operación o auditoría del nodo</h3>
    <pre id="node-out" class="outbox">Seleccione una acción sobre un nodo.</pre>
  </div>
</section>

<section id="tab-links" class="tab-pane">
  <div class="panel">
    <div class="row-between">
      <h2 data-i18n="links_title">Enlaces de replicación configurados</h2>
      <button class="primary" onclick="newLinkForm()" data-i18n="btn_new_link">+ Nuevo enlace</button>
    </div>
    <table>
      <thead><tr><th data-i18n="th_id">ID</th><th data-i18n="th_src_dst">Origen → Destino</th><th data-i18n="lbl_link_conf">Si dos nodos modifican la misma fila</th><th data-i18n="th_int_batch">Intervalo / Lote</th><th data-i18n="th_tbl_rules">Reglas por tabla</th><th data-i18n="th_actions">Acciones</th></tr></thead>
      <tbody id="cfg-links-body"></tbody>
    </table>
  </div>

  <div class="panel" id="link-editor" style="display:none">
    <h3 id="link-ed-title">Editar Enlace</h3>
    <div class="form-grid">
      <label class="fld"><span data-i18n="lbl_link_id">ID del enlace</span> <input id="le-id" placeholder="HQ-TO-BRANCH_A"></label>
      <label class="fld"><span data-i18n="lbl_link_desc">Descripción</span> <input id="le-desc"></label>
      <label class="fld"><span data-i18n="lbl_link_src">Nodo de origen</span> <select id="le-src"></select></label>
      <label class="fld"><span data-i18n="lbl_link_dst">Nodo de destino</span> <select id="le-dst"></select></label>
      <label class="fld"><span data-i18n="lbl_link_poll">Intervalo (ms)</span> <input id="le-poll" type="number" value="2000"></label>
      <label class="fld"><span data-i18n="lbl_link_batch">Tamaño del lote</span> <input id="le-batch" type="number" value="500"></label>
      <label class="fld"><span class="tip" data-i18n="lbl_link_conf" data-i18n-title="tip_conf_policy">Si dos nodos modifican la misma fila</span>
        <select id="le-conf"><option value="newest" data-i18n="opt_newest">Prevalece la modificación más reciente</option><option value="one_way" data-i18n="opt_one_way">Prevalece siempre el origen</option><option value="manual" data-i18n="opt_manual">Prevalece la más reciente, y queda por revisar</option></select>
      </label>
      <label class="fld"><span class="tip" data-i18n="lbl_link_init" data-i18n-title="tip_init_sync">Si los nodos difieren al comenzar</span>
        <select id="le-init"><option value="ask" data-i18n="opt_ask">Detenerse y consultar</option><option value="replica" data-i18n="opt_replica">Prevalece el origen</option><option value="merge" data-i18n="opt_merge">Conservar las filas de ambos</option></select>
      </label>
      <label class="fld"><span data-i18n="lbl_link_excl">Tablas excluidas (separadas por comas)</span> <input id="le-excl" placeholder="TMP_LOG, CACHE"></label>
      <label class="chk-line"><input id="le-en" type="checkbox" checked> <span data-i18n="chk_link_en">Enlace habilitado</span></label>
      <label class="chk-line"><input id="le-ibatch" type="checkbox" checked> <span class="tip" data-i18n="chk_link_ibatch" data-i18n-title="tip_ibatch">Usar la API IBatch (FB 4/5)</span></label>
    </div>
    <div class="row-between" style="margin-top:12px">
      <h3 data-i18n="schema_picker_title">Selector de tablas, columnas y claves (origen)</h3>
      <div class="controls">
        <button onclick="loadLinkSchema()" data-i18n="btn_load_schema">Cargar esquema desde el origen</button>
        <button class="sm" onclick="selectAllSchemaTables(true)" data-i18n="btn_check_all">Marcar todas</button>
        <button class="sm" onclick="selectAllSchemaTables(false)" data-i18n="btn_uncheck_all">Replicar todas (sin filtro)</button>
      </div>
    </div>
    <div id="schema-box" class="sub">Presioná "Cargar esquema desde origen" para inspeccionar tablas, PKs y columnas reales.</div>
    <div class="controls" style="margin-top:12px">
      <button class="primary" onclick="applyLinkForm()" data-i18n="btn_apply_link_draft">Aplicar enlace en el borrador</button>
      <button onclick="document.getElementById('link-editor').style.display='none'" data-i18n="btn_cancel">Cancelar</button>
    </div>
  </div>
</section>

<section id="tab-settings" class="tab-pane">
  <div class="panel">
    <h2 data-i18n="settings_title">Configuración general, web y log</h2>
    <div class="form-grid">
      <label class="fld"><span data-i18n="lbl_inst">Nombre de la instancia</span> <input id="ge-inst"></label>
      <label class="fld"><span class="tip" data-i18n="lbl_gc" data-i18n-title="tip_gc_interval">Purgar cada (s)</span> <input id="ge-gc" type="number" min="1"></label>
      <label class="fld"><span class="tip" data-i18n="lbl_ret" data-i18n-title="tip_retention">Conservar eliminaciones y conflictos (días)</span> <input id="ge-ret" type="number" min="1"></label>
      <label class="fld"><span class="tip" data-i18n="lbl_offline" data-i18n-title="tip_offline">Esperar a un nodo sin conexión (días)</span> <input id="ge-offline" type="number" min="1"></label>
      <label class="fld"><span class="tip" data-i18n="lbl_clock_warn" data-i18n-title="tip_clock_warn">Advertir si un reloj difiere (s)</span> <input id="ge-cwarn" type="number" min="1"></label>
      <label class="fld"><span class="tip" data-i18n="lbl_clock_max" data-i18n-title="tip_clock_max">Detener el nodo si difiere (s)</span> <input id="ge-cmax" type="number" min="1"></label>
      <label class="fld"><span data-i18n="lbl_fbc">Ruta de fbclient (opcional)</span> <input id="ge-fbc"></label>
      <label class="fld"><span data-i18n="lbl_whost">Dirección del panel web</span> <input id="we-host"></label>
      <label class="fld"><span data-i18n="lbl_wport">Puerto del panel web</span> <input id="we-port" type="number"></label>
      <label class="fld"><span data-i18n="lbl_wlang">Idioma</span>
        <select id="we-lang">
          <option value="auto" data-i18n="opt_lang_auto">Automático (sistema / navegador)</option>
          <option value="en">English</option>
          <option value="es">Español</option>
        </select>
      </label>
      <label class="fld"><span data-i18n="lbl_lglvl">Nivel del log</span> <select id="lg-lvl"><option>INFO</option><option>DEBUG</option><option>TRACE</option><option>WARN</option><option>ERROR</option></select></label>
      <label class="fld"><span data-i18n="lbl_lgdir">Carpeta del log</span> <input id="lg-dir"></label>
      <label class="chk-line"><input id="ge-ev" type="checkbox"> <span class="tip" data-i18n="chk_events" data-i18n-title="tip_events">Detectar los cambios mediante eventos</span></label>
    </div>
    <button class="primary" onclick="applyGeneralSettings()" data-i18n="btn_apply_settings">Aplicar y guardar configuración</button>
  </div>
</section>

<section id="tab-logs" class="tab-pane">
  <div class="panel">
    <div class="row-between">
      <h2 data-i18n="logs_title">Log en tiempo real</h2>
      <div class="controls">
        <input id="log-filter" data-i18n-ph="ph_log_filter" placeholder="Filtrar texto...">
        <label class="chk-line" style="margin:0"><input id="log-pause" type="checkbox"> <span data-i18n="chk_log_pause">Pausar</span></label>
        <button onclick="refreshLogs()" data-i18n="btn_log_refresh">Actualizar</button>
      </div>
    </div>
    <pre id="logs-box" class="outbox" style="max-height:520px"></pre>
  </div>
</section>

<dialog id="sync-dlg" class="panel">
  <h3 id="sync-title"></h3>
  <p class="sub" id="sync-text"></p>
  <div class="controls" style="flex-direction:column; align-items:stretch">
    <button class="danger" id="sync-replica" onclick="requestSync('replica')"></button>
    <button id="sync-merge" onclick="requestSync('merge')"></button>
    <button onclick="requestSync('')" id="sync-config"></button>
    <button onclick="document.getElementById('sync-dlg').close()" data-i18n="btn_cancel">Cancelar</button>
  </div>
</dialog>
<dialog id="about-dlg" class="panel" aria-labelledby="about-title">
  <h3 id="about-title">PetrelMesh</h3>
  <p><span data-i18n="about_version">Versión</span> )HTML" PETRELMESH_VERSION R"HTML(</p>
  <p>Jorge Andrés Brugger · ideaworks</p>
  <p><a href="https://ideaworks.com.ar/software/petrelmesh/" target="_blank" rel="noopener noreferrer">ideaworks.com.ar/software/petrelmesh/</a></p>
  <p><span data-i18n="about_repo">Código fuente:</span> <a href="https://github.com/jabrugger/PetrelMesh" target="_blank" rel="noopener noreferrer">github.com/jabrugger/PetrelMesh</a></p>
  <p class="sub" data-i18n="about_license">Licencia MIT</p>
  <form method="dialog"><button data-i18n="btn_close">Cerrar</button></form>
</dialog>
<div id="toast" class="toast"></div>
)HTML"

R"HTML(
<script>
const I18N = {
  en: {
    kpi_active: 'Active links',
    kpi_pending: 'To send',
    kpi_applied: 'Rows applied',
    kpi_owed: 'Not applied yet',
    kpi_conf: 'Conflicts to review',
    sec_links_title: 'Replication links',
    sec_nodes_title: 'Nodes',
    sec_owed_title: 'Rows not applied yet',
    sec_conf_title: 'Conflicts',
    th_applied: 'Applied',
    th_engine: 'Engine',
    th_clock: 'Clock',
    th_notice: 'Change notice',
    th_table: 'Table',
    th_pk: 'Key',
    th_reason: 'Reason',
    th_since: 'Since',
    th_next: 'Next attempt',
    th_winner: 'Kept',
    th_lost: 'Set aside',
    st_STARTING: 'starting',
    st_RUNNING: 'running',
    st_PAUSED: 'paused',
    st_SYNCING: 'reconciling',
    st_NEEDS_DECISION: 'needs a decision',
    st_ELSEWHERE: 'attended by another process',
    st_RECONNECTING: 'reconnecting',
    st_ERROR: 'error',
    st_STOPPED: 'stopped',
    st_connected: 'connected',
    st_disconnected: 'disconnected',
    st_conf_N: 'noted',
    st_conf_O: 'to review',
    st_conf_R: 'resolved',
    note_decision: '{source} and {target} have different rows and nothing says which ones are right.',
    btn_decide: 'Decide…',
    by_events: 'immediate',
    by_polling: 'every interval',
    clock_ok: 'on time',
    row_busy: 'the row was in use',
    a_deletion: 'a deletion',
    another_node: 'another node',
    edit_of: 'edited in {node}, {when}',
    btn_wake: 'Now',
    btn_sync: 'Reconcile…',
    btn_retry_all: 'Retry all',
    btn_accept: 'Accept',
    btn_restore: 'Bring back',
    confirm_restore: 'Write the set-aside edit again? It becomes a new edit of {node} and replaces the current row in every node.',
    empty_owed: 'Every row received has been applied.',
    empty_conf: 'No conflicts recorded.',
    empty_mon_nodes: 'No nodes in use yet.',
    sync_title: 'Reconcile {source} and {target}',
    sync_text: 'Compares both nodes row by row. Rows whose history is known are settled by themselves; this is about the ones that differ and nothing says which one is right.',
    sync_replica: 'In those rows {source} is right (the ones that only {target} has are deleted)',
    sync_merge: 'Keep the rows of both (where they differ, {source} is right)',
    sync_config: 'Compare again, following the configuration of the link',
    sync_asked: 'Requested. The link reconciles both nodes and then goes on.',
    action_err: 'It could not be done: {err}',
    node_out_empty: 'Choose an action on a node: Test, Prepare, or one of the audits.',
    lbl_link_conf: 'If two nodes edit the same row',
    opt_newest: 'The most recent edit stays',
    opt_one_way: 'The source is always right',
    opt_manual: 'The most recent stays, and I review it',
    opt_from_link: '(as the link)',
    lbl_link_init: 'If the nodes differ at the start',
    opt_ask: 'Stop and ask me',
    opt_replica: 'The source is right',
    opt_merge: 'Keep the rows of both',
    lbl_gc: 'Clean up every (sec)',
    lbl_ret: 'Keep deletions and conflicts (days)',
    lbl_offline: 'Wait for a node that is down (days)',
    lbl_clock_warn: 'Warn if a clock is off by (sec)',
    lbl_clock_max: 'Stop the node if it is off by (sec)',
    chk_events: 'Learn about changes through events',
    btn_init_db: 'Prepare',
    no_replica: 'On node {node}, {n} table(s) will NOT replicate:',
    perm_warn: 'On node {node}, user {user} lacks permissions on {n} table(s). Their changes will wait until it has them.',
    altering_warn: 'On node {node}, {n} trigger(s) modify the row being written. If they also do it with rows that arrive from another node, the nodes end up different and nobody notices:',
    altering_how: 'For them not to act on what PetrelMesh writes, their body has to start with:',
    open_warn: 'Capture changed on {node} while {n} connection(s) were open. What those programs write with statements they had already prepared is NOT replicated until they connect again. Restart them:',
    tip_refresh: 'Read the state of links, nodes, rows not applied and conflicts again.',
    tip_pending: 'Rows changed in the source that the target has not received yet.',
    tip_applied: 'Rows written in the target since the service started.',
    tip_owed: 'Rows that arrived but could not be written: somebody was using them, a permission is missing, or the target rejects them. They are retried by themselves and never lost.',
    tip_conf: 'Two nodes edited the same row without knowing about each other. One edit stayed everywhere; the other is kept here and can be brought back.',
    tip_cycle: 'Duration of the last batch of this link.',
    tip_clock: 'Difference between the clock of that server and the one of this computer. It decides which edit is the most recent.',
    tip_events: 'With events, Firebird tells right away that something changed. Without them, changes are looked for at every interval.',
    tip_pause: 'Pause this link. Changes keep being written down and are sent when it resumes.',
    tip_wake: 'Look for changes now, without waiting for the interval.',
    tip_sync: 'Compare both nodes in full and settle the differences.',
    tip_accept: 'What stayed is right. Only marks the conflict as resolved.',
    tip_restore: 'Write the set-aside edit again, as a new edit of that node.',
    tip_init_db: 'Create or update what PetrelMesh needs in this database: control tables, replication user and capture triggers. Repeat it after changing tables or links.',
    tip_audit_trig: 'Check that the triggers of the application do not repeat their work when replication writes.',
    tip_patch_trig: 'Add to those triggers a condition so that they do nothing when replication writes.',
    tip_conf_policy: 'What happens when both nodes changed the row before hearing from each other. The edit that does not stay is always kept in Conflicts.',
    tip_init_sync: 'Only for rows that differ when the link starts and nothing says which one is right. An empty table is always filled.',
    tip_gc_interval: 'How often what every node already has is deleted from the control tables.',
    tip_retention: 'Must be longer than the age of the oldest backup you would restore.',
    tip_offline: 'After this time without hearing from a node, its pending changes stop being kept and it has to be reconciled when it comes back.',
    tip_clock_warn: 'A warning is logged when a server is further than this from the right time.',
    tip_clock_max: 'With a clock this wrong, the most recent edit cannot be told. The node stops sending changes until it is set right.',
    tip_ibatch: 'Send rows in groups (Firebird 4 and 5). Faster; Firebird 3 always works row by row.',
    page_title: 'PetrelMesh — Firebird Monitor & Configurator',
    hdr_sub: 'Multi-master logical replicator for Firebird 3 / 4 / 5 · Monitor & Configurator',
    dirty_pill: 'Unsaved changes',
    btn_save_reload: 'Save & reload engine',
    btn_refresh: 'Refresh',
    btn_about: 'About',
    btn_close: 'Close',
    about_version: 'Version',
    about_repo: 'Source code:',
    about_license: 'MIT License',
    tab_monitor: 'Monitor',
    tab_nodes: 'Nodes',
    tab_links: 'Links & Tables',
    tab_settings: 'General Settings',
    tab_logs: 'Live Logs',
    th_link: 'Link',
    th_src_dst: 'Source → Target',
    th_engines: 'Engines',
    th_state: 'State',
    th_conflicts: 'Conflicts',
    th_cycle: 'Cycle',
    th_error: 'Error',
    th_actions: 'Actions',
    th_node: 'Node',
    th_id: 'ID',
    th_retries: 'Retries',
    th_db: 'Database',
    th_user: 'User',
    th_charset: 'Charset',
    th_wirecrypt: 'WireCrypt',
    th_int_batch: 'Interval / Batch',
    th_tbl_rules: 'Table Rules',
    nodes_title: 'Configured Firebird Nodes',
    btn_new_node: '+ New Node',
    lbl_node_id: 'Node ID',
    ph_node_id: 'E.g.: HQ',
    lbl_node_db: 'Connection String (host:path)',
    lbl_node_user: 'Replication User',
    lbl_node_pwd: 'Replication Password',
    lbl_node_suser: 'Admin User (SYSDBA)',
    lbl_node_spwd: 'Admin Password',
    ph_keep_pwd: '(leave empty to keep existing)',
    lbl_node_cs: 'Charset',
    lbl_node_wc: 'WireCrypt',
    lbl_node_ac: 'AuthClient',
    btn_apply_draft: 'Apply to draft',
    btn_cancel: 'Cancel',
    node_out_title: 'Operation / node audit output',
    links_title: 'Configured Replication Links',
    btn_new_link: '+ New Link',
    lbl_link_id: 'Link ID',
    lbl_link_desc: 'Description',
    lbl_link_src: 'Source Node',
    lbl_link_dst: 'Target Node',
    lbl_link_poll: 'Poll (ms)',
    lbl_link_batch: 'Batch Size',
    lbl_link_excl: 'Excluded Tables (comma)',
    chk_link_en: 'Link enabled',
    chk_link_ibatch: 'Use IBatch API (FB 4/5)',
    schema_picker_title: 'Visual Table, Column & PK Selector (Source)',
    btn_load_schema: 'Load schema from source',
    btn_check_all: 'Check all',
    btn_uncheck_all: 'Default all (no filter)',
    btn_apply_link_draft: 'Apply link to draft',
    settings_title: 'General, Web & Logging Settings',
    lbl_inst: 'Instance Name',
    lbl_fbc: 'fbclient.dll Path (optional)',
    lbl_whost: 'Web Host',
    lbl_wport: 'Web Port',
    lbl_wlang: 'UI Language',
    opt_lang_auto: 'Automatic (OS / browser)',
    lbl_lglvl: 'Log Level',
    lbl_lgdir: 'Logs Directory',
    btn_apply_settings: 'Apply & save configuration',
    logs_title: 'Real-time Logs',
    ph_log_filter: 'Filter text...',
    chk_log_pause: 'Pause',
    btn_log_refresh: 'Refresh',
    prompt_token: 'Enter API auth_token:',
    save_ok: 'Configuration saved to {path} and engine reloaded.',
    save_restart: ' (Changes to Web/Logs/fbclient require restarting the process).',
    save_err: 'Failed to save: {err}',
    unknown: 'unknown',
    btn_edit: 'Edit',
    btn_test: 'Test',
    btn_audit_trig: 'Audit Triggers',
    btn_patch_trig: 'Patch Triggers',
    btn_sequences: 'Sequences',
    btn_delete: 'Delete',
    btn_edit_tables: 'Edit / Tables',
    all_tables: 'All',
    n_tables: '{n} table(s)',
    node_new_title: 'New Node',
    node_edit_title: 'Edit Node: {id}',
    node_req_err: 'Node ID and Connection String are required',
    confirm_del_node: 'Delete node {id}?',
    running_act: 'Running {act} on {id}...',
    link_new_title: 'New Link',
    link_edit_title: 'Edit Link: {id}',
    schema_hint_new: 'Click "Load schema from source" to inspect tables, PKs and columns, or leave empty to replicate all tables with a PK automatically.',
    schema_hint_all: 'No specific rules (replicates all tables with a PK). Click "Load schema from source" to select specific tables/columns.',
    schema_hint_rules: 'Current rules ({n} table(s)). Click "Load schema from source" to edit columns visually.',
    pick_src_node: 'Select a source node first',
    loading_meta: 'Loading metadata from {id}...',
    conn_failed: 'connection failed',
    keyless_tag: 'not replicated: no primary key',
    keyless_warn: '{n} table(s) will NOT be replicated because they have no primary key: {list}',
    perm_how: 'An administrator of that database can grant them with the following. Then repeat this step, as there may be more:',
    perm_err: 'Could not check the permissions of {user}, the replication user, on node {node}: {err}',
    ph_dst_tbl: 'Target table (optional)',
    link_req_err: 'ID, Source, and Target are required',
    confirm_del_link: 'Delete link {id}?',
    btn_resume: 'Resume',
    btn_pause: 'Pause',
    empty_links: 'No links configured yet. Add your nodes and links in the Nodes and Links tabs.',
    empty_nodes: 'No Firebird nodes configured yet. Click "+ New Node" to get started.',
    empty_cfg_links: 'No replication links configured yet. Click "+ New Link" to connect two nodes.',
    btn_retry: 'Retry',
    tip_save_reload: 'Write changes to petrelmesh.toml and hot-reload nodes and replication links.',
    tip_resume: 'Resume this paused replication link.',
    tip_test_node: 'Verify network connectivity and credentials to this Firebird database.',
    tip_sequences: 'Inspect Firebird generators/sequences across nodes for multi-master collision risks.',
  },
)HTML"

R"HTML(
  es: {
    kpi_active: 'Enlaces activos',
    kpi_pending: 'Por enviar',
    kpi_applied: 'Filas aplicadas',
    kpi_owed: 'Sin aplicar',
    kpi_conf: 'Conflictos por revisar',
    sec_links_title: 'Enlaces de replicación',
    sec_nodes_title: 'Nodos',
    sec_owed_title: 'Filas sin aplicar',
    sec_conf_title: 'Conflictos',
    th_applied: 'Aplicadas',
    th_engine: 'Motor',
    th_clock: 'Reloj',
    th_notice: 'Detección de cambios',
    th_table: 'Tabla',
    th_pk: 'Clave',
    th_reason: 'Motivo',
    th_since: 'Desde',
    th_next: 'Próximo intento',
    th_winner: 'Prevaleció',
    th_lost: 'Se guardó aparte',
    st_STARTING: 'iniciando',
    st_RUNNING: 'en marcha',
    st_PAUSED: 'en pausa',
    st_SYNCING: 'conciliando',
    st_NEEDS_DECISION: 'requiere una decisión',
    st_ELSEWHERE: 'lo atiende otro proceso',
    st_RECONNECTING: 'reconectando',
    st_ERROR: 'error',
    st_STOPPED: 'detenido',
    st_connected: 'conectado',
    st_disconnected: 'sin conexión',
    st_conf_N: 'registrado',
    st_conf_O: 'por revisar',
    st_conf_R: 'resuelto',
    note_decision: '{source} y {target} tienen filas distintas y ninguna versión indica cuáles son las correctas.',
    btn_decide: 'Decidir…',
    by_events: 'inmediato',
    by_polling: 'por intervalo',
    clock_ok: 'sincronizado',
    row_busy: 'la fila estaba en uso',
    a_deletion: 'una eliminación',
    another_node: 'otro nodo',
    edit_of: 'modificada en {node}, {when}',
    btn_wake: 'Buscar cambios',
    btn_sync: 'Conciliar…',
    btn_retry_all: 'Reintentar todas',
    btn_accept: 'Aceptar',
    btn_restore: 'Restaurar',
    confirm_restore: '¿Volver a escribir la modificación guardada? Se registra como una modificación nueva de {node} y reemplaza la fila actual en todos los nodos.',
    empty_owed: 'Todas las filas recibidas están aplicadas.',
    empty_conf: 'Sin conflictos registrados.',
    empty_mon_nodes: 'Todavía no hay nodos en uso.',
    sync_title: 'Conciliar {source} y {target}',
    sync_text: 'Compara los dos nodos fila por fila. Las filas con versión conocida se resuelven automáticamente; esta opción decide sobre las que difieren sin que ninguna versión indique cuál es la correcta.',
    sync_replica: 'En esas filas prevalece {source} (se eliminan las que solo tiene {target})',
    sync_merge: 'Conservar las filas de ambos (donde difieren, prevalece {source})',
    sync_config: 'Volver a comparar, según la configuración del enlace',
    sync_asked: 'Solicitud registrada. El enlace concilia los dos nodos y después continúa.',
    action_err: 'No se pudo completar la operación: {err}',
    node_out_empty: 'Elija una acción sobre un nodo: Probar, Preparar o una de las auditorías.',
    lbl_link_conf: 'Si dos nodos modifican la misma fila',
    opt_newest: 'Prevalece la modificación más reciente',
    opt_one_way: 'Prevalece siempre el origen',
    opt_manual: 'Prevalece la más reciente, y queda por revisar',
    opt_from_link: '(según el enlace)',
    lbl_link_init: 'Si los nodos difieren al comenzar',
    opt_ask: 'Detenerse y consultar',
    opt_replica: 'Prevalece el origen',
    opt_merge: 'Conservar las filas de ambos',
    lbl_gc: 'Purgar cada (s)',
    lbl_ret: 'Conservar eliminaciones y conflictos (días)',
    lbl_offline: 'Esperar a un nodo sin conexión (días)',
    lbl_clock_warn: 'Advertir si un reloj difiere (s)',
    lbl_clock_max: 'Detener el nodo si difiere (s)',
    chk_events: 'Detectar los cambios mediante eventos',
    btn_init_db: 'Preparar',
    no_replica: 'En el nodo {node}, {n} tabla(s) NO se replican:',
    perm_warn: 'En el nodo {node}, al usuario {user} le faltan permisos en {n} tabla(s). Los cambios de esas tablas quedan en espera hasta que los tenga.',
    altering_warn: 'En el nodo {node}, {n} trigger(s) modifican la fila que se está escribiendo. Si también lo hacen con las filas que llegan de otro nodo, los nodos quedan distintos sin que nadie lo advierta:',
    altering_how: 'Para que no actúen sobre lo que escribe PetrelMesh, su cuerpo debe comenzar con:',
    open_warn: 'La captura cambió en {node} mientras había {n} conexión(es) abierta(s). Lo que esos programas escriban con sentencias ya preparadas NO se replica hasta que vuelvan a conectarse. Reinícielos:',
    tip_refresh: 'Vuelve a consultar el estado de enlaces, nodos, filas sin aplicar y conflictos.',
    tip_pending: 'Filas modificadas en el origen que el destino todavía no recibió.',
    tip_applied: 'Filas escritas en el destino desde que se inició el servicio.',
    tip_owed: 'Filas recibidas que no se pudieron escribir: estaban en uso, falta un permiso o el destino las rechaza. Se reintentan automáticamente y no se pierden.',
    tip_conf: 'Dos nodos modificaron la misma fila sin conocer el cambio del otro. Una modificación prevaleció en todos los nodos; la otra se guarda aquí y se puede restaurar.',
    tip_cycle: 'Duración del último lote de este enlace.',
    tip_clock: 'Diferencia entre el reloj de ese servidor y el de este equipo. Determina qué modificación es la más reciente.',
    tip_events: 'Con eventos, Firebird avisa en el momento en que algo cambió. Sin ellos, los cambios se buscan en cada intervalo.',
    tip_pause: 'Pausa este enlace. Los cambios se siguen registrando y se envían al reanudarlo.',
    tip_wake: 'Busca cambios de inmediato, sin esperar al próximo intervalo.',
    tip_sync: 'Compara los dos nodos por completo y resuelve las diferencias.',
    tip_accept: 'La modificación que prevaleció es correcta. Solo marca el conflicto como resuelto.',
    tip_restore: 'Vuelve a escribir la modificación guardada, como una modificación nueva de ese nodo.',
    tip_init_db: 'Crea o actualiza lo que PetrelMesh necesita en esta base de datos: tablas de control, usuario de replicación y triggers de captura. Repita este paso después de cambiar tablas o enlaces.',
    tip_audit_trig: 'Comprueba que los triggers de la aplicación no repitan su trabajo cuando escribe el replicador.',
    tip_patch_trig: 'Agrega a esos triggers una condición para que no actúen cuando escribe el replicador.',
    tip_conf_policy: 'Qué ocurre cuando los dos nodos modificaron la fila antes de conocer el cambio del otro. La modificación descartada se guarda siempre en Conflictos.',
    tip_init_sync: 'Solo para las filas que difieren cuando el enlace comienza y ninguna versión indica cuál es la correcta. Una tabla vacía se llena siempre.',
    tip_gc_interval: 'Frecuencia con que se elimina de las tablas de control lo que todos los nodos ya recibieron.',
    tip_retention: 'Debe superar la antigüedad de la copia de seguridad más vieja que se restauraría.',
    tip_offline: 'Pasado este tiempo sin conexión con un nodo, se dejan de conservar sus cambios pendientes, y al volver se lo concilia por completo.',
    tip_clock_warn: 'Se registra una advertencia en el log cuando el reloj de un servidor se desvía más que este valor.',
    tip_clock_max: 'Con un reloj tan desviado no se puede determinar qué modificación es la más reciente. El nodo deja de enviar cambios hasta que se corrija.',
    tip_ibatch: 'Envía las filas en grupos (Firebird 4 y 5), lo que es más rápido. Con Firebird 3 se envían siempre una por una.',
    page_title: 'PetrelMesh — Monitor y configurador',
    hdr_sub: 'Replicador multimaestro para Firebird 3 / 4 / 5 · Monitor y configurador',
    dirty_pill: 'Cambios sin guardar',
    btn_save_reload: 'Guardar y recargar el motor',
    btn_refresh: 'Actualizar',
    btn_about: 'Acerca de',
    btn_close: 'Cerrar',
    about_version: 'Versión',
    about_repo: 'Código fuente:',
    about_license: 'Licencia MIT',
    tab_monitor: 'Monitor',
    tab_nodes: 'Nodos',
    tab_links: 'Enlaces y tablas',
    tab_settings: 'Configuración general',
    tab_logs: 'Log en tiempo real',
    th_link: 'Enlace',
    th_src_dst: 'Origen → Destino',
    th_engines: 'Motores',
    th_state: 'Estado',
    th_conflicts: 'Conflictos',
    th_cycle: 'Ciclo',
    th_error: 'Error',
    th_actions: 'Acciones',
    th_node: 'Nodo',
    th_id: 'ID',
    th_retries: 'Reintentos',
    th_db: 'Base de datos',
    th_user: 'Usuario',
    th_charset: 'Charset',
    th_wirecrypt: 'WireCrypt',
    th_int_batch: 'Intervalo / Lote',
    th_tbl_rules: 'Reglas por tabla',
    nodes_title: 'Nodos Firebird configurados',
    btn_new_node: '+ Nuevo nodo',
    lbl_node_id: 'ID del nodo',
    ph_node_id: 'Ej.: HQ',
    lbl_node_db: 'Cadena de conexión (host:ruta)',
    lbl_node_user: 'Usuario de replicación',
    lbl_node_pwd: 'Contraseña de replicación',
    lbl_node_suser: 'Usuario administrador (SYSDBA)',
    lbl_node_spwd: 'Contraseña del administrador',
    ph_keep_pwd: '(dejar vacío para conservar)',
    lbl_node_cs: 'Charset',
    lbl_node_wc: 'WireCrypt',
    lbl_node_ac: 'AuthClient',
    btn_apply_draft: 'Aplicar en el borrador',
    btn_cancel: 'Cancelar',
    node_out_title: 'Resultado de la operación o auditoría del nodo',
    links_title: 'Enlaces de replicación configurados',
    btn_new_link: '+ Nuevo enlace',
    lbl_link_id: 'ID del enlace',
    lbl_link_desc: 'Descripción',
    lbl_link_src: 'Nodo de origen',
    lbl_link_dst: 'Nodo de destino',
    lbl_link_poll: 'Intervalo (ms)',
    lbl_link_batch: 'Tamaño del lote',
    lbl_link_excl: 'Tablas excluidas (separadas por comas)',
    chk_link_en: 'Enlace habilitado',
    chk_link_ibatch: 'Usar la API IBatch (FB 4/5)',
    schema_picker_title: 'Selector de tablas, columnas y claves (origen)',
    btn_load_schema: 'Cargar esquema desde el origen',
    btn_check_all: 'Marcar todas',
    btn_uncheck_all: 'Replicar todas (sin filtro)',
    btn_apply_link_draft: 'Aplicar enlace en el borrador',
    settings_title: 'Configuración general, web y log',
    lbl_inst: 'Nombre de la instancia',
    lbl_fbc: 'Ruta de fbclient (opcional)',
    lbl_whost: 'Dirección del panel web',
    lbl_wport: 'Puerto del panel web',
    lbl_wlang: 'Idioma',
    opt_lang_auto: 'Automático (sistema / navegador)',
    lbl_lglvl: 'Nivel del log',
    lbl_lgdir: 'Carpeta del log',
    btn_apply_settings: 'Aplicar y guardar configuración',
    logs_title: 'Log en tiempo real',
    ph_log_filter: 'Filtrar texto...',
    chk_log_pause: 'Pausar',
    btn_log_refresh: 'Actualizar',
    prompt_token: 'Ingrese el auth_token de la API:',
    save_ok: 'Configuración guardada en {path}; se recargó el motor.',
    save_restart: ' Los cambios en web, log o fbclient requieren reiniciar el proceso.',
    save_err: 'Error al guardar: {err}',
    unknown: 'desconocido',
    btn_edit: 'Editar',
    btn_test: 'Probar',
    btn_audit_trig: 'Auditar triggers',
    btn_patch_trig: 'Corregir triggers',
    btn_sequences: 'Secuencias',
    btn_delete: 'Eliminar',
    btn_edit_tables: 'Editar / tablas',
    all_tables: 'Todas',
    n_tables: '{n} tabla(s)',
    node_new_title: 'Nuevo nodo',
    node_edit_title: 'Editar nodo: {id}',
    node_req_err: 'El ID y la cadena de conexión son obligatorios',
    confirm_del_node: '¿Eliminar el nodo {id}?',
    running_act: 'Ejecutando {act} en {id}...',
    link_new_title: 'Nuevo enlace',
    link_edit_title: 'Editar enlace: {id}',
    schema_hint_new: 'Presione "Cargar esquema desde el origen" para ver las tablas, claves y columnas reales, o deje el enlace sin reglas para replicar todas las tablas con clave primaria.',
    schema_hint_all: 'Sin reglas específicas (se replican todas las tablas con clave primaria). Presione "Cargar esquema desde el origen" para elegir tablas y columnas.',
    schema_hint_rules: 'Reglas actuales: {n} tabla(s). Presione "Cargar esquema desde el origen" para editar las columnas.',
    pick_src_node: 'Seleccione un nodo de origen',
    loading_meta: 'Cargando metadatos desde {id}...',
    conn_failed: 'falló la conexión',
    keyless_tag: 'no se replica: sin clave primaria',
    keyless_warn: '{n} tabla(s) NO se replican porque no tienen clave primaria: {list}',
    perm_how: 'Un administrador de esa base de datos puede otorgarlos con lo siguiente. Después repita este paso, porque puede faltar algún otro:',
    perm_err: 'No se pudieron comprobar los permisos de {user}, el usuario de replicación, en el nodo {node}: {err}',
    ph_dst_tbl: 'Tabla de destino (opcional)',
    link_req_err: 'El ID, el origen y el destino son obligatorios',
    confirm_del_link: '¿Eliminar el enlace {id}?',
    btn_resume: 'Reanudar',
    btn_pause: 'Pausar',
    empty_links: 'Todavía no hay enlaces configurados. Agregue los nodos y enlaces en las pestañas correspondientes.',
    empty_nodes: 'Todavía no hay nodos configurados. Presione "+ Nuevo nodo" para comenzar.',
    empty_cfg_links: 'Todavía no hay enlaces configurados. Presione "+ Nuevo enlace" para conectar dos nodos.',
    btn_retry: 'Reintentar',
    tip_save_reload: 'Guarda los cambios en petrelmesh.toml y recarga nodos y enlaces sin detener el servicio.',
    tip_resume: 'Reanuda este enlace pausado.',
    tip_test_node: 'Comprueba la conexión y las credenciales de esta base de datos.',
    tip_sequences: 'Revisa las secuencias de los nodos para prevenir claves repetidas entre ellos.',
  }
};
)HTML"

R"HTML(
let appCfg = null;
let editingNodeIdx = -1;
let editingLinkIdx = -1;
let nodeOutHasResult = false;
let loadedSchema = [];
let dirty = false;
let authPromptDismissed = false;
let lastStatusData = null;
let lastOwedData = null;
let lastConfData = null;

function detectBrowserLang() {
  return /^es\b/i.test(navigator.language || '') ? 'es' : 'en';
}
function resolveLang() {
  const ls = localStorage.getItem('petrelmesh_lang');
  if (ls === 'en' || ls === 'es') return ls;
  const cfgLang = (appCfg && appCfg.web && appCfg.web.language) ? appCfg.web.language : 'auto';
  if (cfgLang === 'en' || cfgLang === 'es') return cfgLang;
  return detectBrowserLang();
}
let currentLang = resolveLang();

function t(key, vars = null) {
  const dict = I18N[currentLang] || I18N.en;
  let s = (key in dict) ? dict[key] : ((I18N.en && key in I18N.en) ? I18N.en[key] : key);
  if (vars) {
    for (const [k, v] of Object.entries(vars)) s = s.replaceAll('{' + k + '}', String(v));
  }
  return s;
}
function setUiLang(lang) {
  if (lang !== 'en' && lang !== 'es') return;
  localStorage.setItem('petrelmesh_lang', lang);
  currentLang = lang;
  applyTranslations();
  refreshAll();
}
function applyTranslations() {
  document.documentElement.lang = currentLang;
  document.title = t('page_title');
  const bEn = document.getElementById('lang-en');
  const bEs = document.getElementById('lang-es');
  if (bEn) bEn.classList.toggle('active', currentLang === 'en');
  if (bEs) bEs.classList.toggle('active', currentLang === 'es');
  document.querySelectorAll('[data-i18n]').forEach(el => { el.textContent = t(el.dataset.i18n); });
  document.querySelectorAll('[data-i18n-ph]').forEach(el => { el.placeholder = t(el.dataset.i18nPh); });
  document.querySelectorAll('[data-i18n-title]').forEach(el => { el.title = t(el.dataset.i18nTitle); });
  if (!nodeOutHasResult) {
    const out = document.getElementById('node-out');
    if (out) out.textContent = t('node_out_empty');
  }
  if (document.getElementById('node-editor').style.display !== 'none') {
    document.getElementById('node-ed-title').textContent = (editingNodeIdx >= 0 && appCfg?.nodes?.[editingNodeIdx])
      ? t('node_edit_title', { id: appCfg.nodes[editingNodeIdx].id })
      : t('node_new_title');
  }
  if (document.getElementById('link-editor').style.display !== 'none') {
    const l = (editingLinkIdx >= 0 && appCfg?.links?.[editingLinkIdx]) ? appCfg.links[editingLinkIdx] : null;
    document.getElementById('link-ed-title').textContent = l ? t('link_edit_title', { id: l.id }) : t('link_new_title');
    if (loadedSchema.length === 0) {
      if (l) renderExistingLinkRules(l);
      else document.getElementById('schema-box').textContent = t('schema_hint_new');
    }
  }
  renderConfigViews();
  renderMonitorViews();
}

function toast(msg, isErr = false) {
  const el = document.getElementById('toast');
  el.textContent = msg;
  el.style.borderColor = isErr ? '#ef4444' : '#e85d1a';
  el.style.display = 'block';
  clearTimeout(el._t);
  el._t = setTimeout(() => el.style.display = 'none', 4500);
}
function markDirty(v = true) {
  dirty = v;
  document.getElementById('dirty-pill').style.display = v ? 'inline-block' : 'none';
}
function esc(s) {
  return String(s ?? '').replace(/[&<>"']/g, c => ({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]));
}
function badgeFor(st) {
  const cls = st === 'RUNNING' ? 'b-ok' : st === 'PAUSED' || st === 'STOPPED' ? 'b-muted' : st === 'ERROR' || st === 'NEEDS_DECISION' ? 'b-err' : 'b-warn';
  return `<span class="badge ${cls}">${esc(t('st_' + st))}</span>`;
}
function when(ms) {
  return ms > 0 ? new Date(ms).toLocaleString(currentLang) : '-';
}
function switchTab(name) {
  document.querySelectorAll('.tab-btn').forEach(b => b.classList.toggle('active', b.dataset.tab === name));
  document.querySelectorAll('.tab-pane').forEach(p => p.classList.toggle('active', p.id === 'tab-' + name));
  if (location.hash !== '#' + name) history.replaceState(null, '', '#' + name);
  if (name === 'logs') refreshLogs();
  if ((name === 'nodes' || name === 'links' || name === 'settings') && !appCfg) loadConfig();
}
async function api(path, method = 'GET', bodyObj = null) {
  const opts = { method, headers: { 'X-PetrelMesh-Language': currentLang } };
  const tok = localStorage.getItem('petrelmesh_token');
  if (tok) opts.headers['Authorization'] = 'Bearer ' + tok;
  if (bodyObj !== null) {
    opts.headers['Content-Type'] = 'application/json';
    opts.body = JSON.stringify(bodyObj);
  }
  const r = await fetch(path, opts);
  if (r.status === 401) {
    if (!authPromptDismissed) {
      const tk = prompt(t('prompt_token'));
      if (tk) {
        localStorage.setItem('petrelmesh_token', tk);
        return api(path, method, bodyObj);
      }
      authPromptDismissed = true;
    }
    throw new Error('Unauthorized');
  }
  return r.json();
}
)HTML"

R"HTML(
async function loadConfig() {
  appCfg = await api('/api/config');
  currentLang = resolveLang();
  applyTranslations();
}
async function saveConfig() {
  if (!appCfg) return;
  const res = await api('/api/config', 'PUT', appCfg);
  if (res.ok) {
    markDirty(false);
    let msg = t('save_ok', { path: res.config_path || 'petrelmesh.toml' });
    if (res.restart_required) msg += t('save_restart');
    toast(msg);
    await loadConfig();
    refreshAll();
  } else {
    toast(t('save_err', { err: res.error || t('unknown') }), true);
  }
}

function renderConfigViews() {
  if (!appCfg) return;
  const nb = document.getElementById('cfg-nodes-body');
  nb.innerHTML = '';
  const nodes = appCfg.nodes || [];
  if (nodes.length === 0) {
    nb.innerHTML = `<tr><td colspan="6" class="sub">${esc(t('empty_nodes'))}</td></tr>`;
  }
  nodes.forEach((n, idx) => {
    const tr = document.createElement('tr');
    tr.innerHTML = `
      <td><strong>${esc(n.id)}</strong></td>
      <td class="mono wrap">${esc(n.database)}</td>
      <td class="mono">${esc(n.user)}</td>
      <td class="mono">${esc(n.charset)}</td>
      <td>${esc(n.wire_crypt)}</td>
      <td>
        <button class="sm" onclick="editNode(${idx})">${esc(t('btn_edit'))}</button>
        <button class="sm" title="${esc(t('tip_test_node'))}" onclick="nodeAction(${idx},'test')">${esc(t('btn_test'))}</button>
        <button class="sm primary" title="${esc(t('tip_init_db'))}" onclick="nodeAction(${idx},'init-db')">${esc(t('btn_init_db'))}</button>
        <button class="sm" title="${esc(t('tip_audit_trig'))}" onclick="nodeAction(${idx},'audit-triggers')">${esc(t('btn_audit_trig'))}</button>
        <button class="sm" title="${esc(t('tip_patch_trig'))}" onclick="nodeAction(${idx},'patch-triggers')">${esc(t('btn_patch_trig'))}</button>
        <button class="sm" title="${esc(t('tip_sequences'))}" onclick="nodeAction(${idx},'audit-sequences')">${esc(t('btn_sequences'))}</button>
        <button class="sm danger" onclick="deleteNode(${idx})">${esc(t('btn_delete'))}</button>
      </td>`;
    nb.appendChild(tr);
  });

  const lb = document.getElementById('cfg-links-body');
  lb.innerHTML = '';
  const links = appCfg.links || [];
  if (links.length === 0) {
    lb.innerHTML = `<tr><td colspan="6" class="sub">${esc(t('empty_cfg_links'))}</td></tr>`;
  }
  links.forEach((l, idx) => {
    const rulesLbl = (l.tables && l.tables.length) ? t('n_tables', { n: l.tables.length }) : t('all_tables');
    const tr = document.createElement('tr');
    tr.innerHTML = `
      <td><strong>${esc(l.id)}</strong><div class="sub">${esc(l.description)}</div></td>
      <td>${esc(l.source)} → ${esc(l.target)}</td>
      <td>${esc(t('opt_' + (l.conflict || 'newest')))}</td>
      <td class="mono">${l.poll_interval_ms}ms / ${l.batch_size}</td>
      <td class="mono">${esc(rulesLbl)}</td>
      <td>
        <button class="sm" onclick="editLink(${idx})">${esc(t('btn_edit_tables'))}</button>
        <button class="sm danger" onclick="deleteLink(${idx})">${esc(t('btn_delete'))}</button>
      </td>`;
    lb.appendChild(tr);
  });

  document.getElementById('ge-inst').value = appCfg.general?.instance_name || '';
  document.getElementById('ge-gc').value = appCfg.general?.gc_interval_sec ?? 300;
  document.getElementById('ge-offline').value = appCfg.general?.max_offline_days ?? 30;
  document.getElementById('ge-cwarn').value = appCfg.general?.clock_warn_sec ?? 2;
  document.getElementById('ge-cmax').value = appCfg.general?.clock_max_sec ?? 300;
  document.getElementById('ge-ret').value = appCfg.general?.retention_days ?? 30;
  document.getElementById('ge-fbc').value = appCfg.general?.fbclient_path || '';
  document.getElementById('ge-ev').checked = !!appCfg.general?.use_events;
  document.getElementById('we-host').value = appCfg.web?.host || '127.0.0.1';
  document.getElementById('we-port').value = appCfg.web?.port ?? 8090;
  document.getElementById('we-lang').value = appCfg.web?.language || 'auto';
  document.getElementById('lg-lvl').value = appCfg.logging?.level || 'INFO';
  document.getElementById('lg-dir').value = appCfg.logging?.dir || 'logs';
}

function newNodeForm() {
  editingNodeIdx = -1;
  document.getElementById('node-ed-title').textContent = t('node_new_title');
  document.getElementById('ne-id').value = '';
  document.getElementById('ne-db').value = '';
  document.getElementById('ne-user').value = 'REPLIC';
  document.getElementById('ne-pwd').value = '';
  document.getElementById('ne-suser').value = 'SYSDBA';
  document.getElementById('ne-spwd').value = '';
  document.getElementById('ne-cs').value = 'ISO8859_1';
  document.getElementById('ne-wc').value = 'Enabled';
  document.getElementById('ne-ac').value = 'Srp256,Srp,Legacy_Auth,Win_Sspi';
  document.getElementById('node-editor').style.display = 'block';
}
function editNode(idx) {
  editingNodeIdx = idx;
  const n = appCfg.nodes[idx];
  document.getElementById('node-ed-title').textContent = t('node_edit_title', { id: n.id });
  document.getElementById('ne-id').value = n.id;
  document.getElementById('ne-db').value = n.database;
  document.getElementById('ne-user').value = n.user;
  document.getElementById('ne-pwd').value = '';
  document.getElementById('ne-suser').value = n.sysdba_user || 'SYSDBA';
  document.getElementById('ne-spwd').value = '';
  document.getElementById('ne-cs').value = n.charset || 'ISO8859_1';
  document.getElementById('ne-wc').value = n.wire_crypt || 'Enabled';
  document.getElementById('ne-ac').value = n.auth_client || 'Srp256,Srp,Legacy_Auth,Win_Sspi';
  document.getElementById('node-editor').style.display = 'block';
}
function applyNodeForm() {
  const n = {
    id: document.getElementById('ne-id').value.trim(),
    database: document.getElementById('ne-db').value.trim(),
    user: document.getElementById('ne-user').value.trim(),
    sysdba_user: document.getElementById('ne-suser').value.trim(),
    charset: document.getElementById('ne-cs').value.trim(),
    wire_crypt: document.getElementById('ne-wc').value,
    auth_client: document.getElementById('ne-ac').value.trim()
  };
  const pwd = document.getElementById('ne-pwd').value;
  const spwd = document.getElementById('ne-spwd').value;
  if (pwd) n.password = pwd;
  if (spwd) n.sysdba_password = spwd;
  if (!n.id || !n.database) return toast(t('node_req_err'), true);
  if (editingNodeIdx >= 0) {
    const prev = appCfg.nodes[editingNodeIdx];
    const oldId = prev.id;
    const origId = prev.original_id || oldId;
    appCfg.nodes[editingNodeIdx] = Object.assign({}, prev, n, { original_id: origId });
    if (oldId && n.id !== oldId) {
      (appCfg.links || []).forEach(l => {
        if (l.source === oldId) l.source = n.id;
        if (l.target === oldId) l.target = n.id;
      });
    }
  } else {
    appCfg.nodes.push(n);
  }
  document.getElementById('node-editor').style.display = 'none';
  markDirty(true);
  renderConfigViews();
}
function deleteNode(idx) {
  if (!confirm(t('confirm_del_node', { id: appCfg.nodes[idx].id }))) return;
  appCfg.nodes.splice(idx, 1);
  markDirty(true);
  renderConfigViews();
}
async function nodeAction(idx, act) {
  const n = appCfg.nodes[idx];
  const out = document.getElementById('node-out');
  nodeOutHasResult = true;
  out.textContent = t('running_act', { act, id: n.id });
  const method = (act === 'audit-triggers' || act === 'audit-sequences') ? 'GET' : 'POST';
  const body = (method === 'POST') ? (act === 'test' ? { node: n } : {}) : null;
  const res = await api('/api/nodes/' + encodeURIComponent(n.id) + '/' + act, method, body);
  const warns = [], details = [];
  const bad = res.table_problems || [];
  if (bad.length) {
    const w = t('no_replica', { node: n.id, n: bad.length });
    warns.push(w);
    details.push(w + '\n' + bad.map(b => '  ' + b.table + ': ' + b.problem).join('\n'));
  }
  const altering = res.altering_triggers || [];
  if (altering.length) {
    const w = t('altering_warn', { node: n.id, n: altering.length });
    warns.push(w);
    details.push(w + '\n' + altering.map(a => '  ' + a.trigger + ' (' + a.table + '): ' + (a.columns.length ? a.columns.join(', ') : 'UPDATE ' + a.table)).join('\n')
      + '\n' + t('altering_how') + "\n  IF (RDB$GET_CONTEXT('USER_SESSION', 'PETRELMESH_ACTIVE') = '1') THEN EXIT;");
  }
  const open = res.open_connections || [];
  if (open.length) {
    const w = t('open_warn', { node: n.id, n: open.length }), times = {};
    open.forEach(c => times[c] = (times[c] || 0) + 1);
    warns.push(w);
    details.push(w + '\n' + Object.entries(times).map(([c, k]) => '  ' + c + (k > 1 ? ' x' + k : '')).join('\n'));
  }
  (res.permission_problems || []).forEach(p => {
    const w = p.error ? t('perm_err', { user: p.user, node: p.node, err: p.error })
                      : t('perm_warn', { user: p.user, node: p.node, n: p.tables.length });
    warns.push(w);
    details.push(p.error ? w : w + '\n' + t('perm_how') + '\n' + p.grants.map(g => '  ' + g + ';').join('\n'));
  });
  out.textContent = [...details, JSON.stringify(res, null, 2)].join('\n\n');
  if (res.ok && warns.length) return toast(warns.map(w => w.replace(/:$/, '.')).join(' '), true);
  toast(res.ok ? ('OK: ' + act + ' @ ' + n.id) : ('Error: ' + (res.error || act)), !res.ok);
}
)HTML"

R"HTML(
function populateNodeSelects(srcVal, dstVal) {
  const s = document.getElementById('le-src');
  const d = document.getElementById('le-dst');
  s.innerHTML = ''; d.innerHTML = '';
  (appCfg.nodes || []).forEach(n => {
    s.add(new Option(n.id, n.id));
    d.add(new Option(n.id, n.id));
  });
  if (srcVal) s.value = srcVal;
  if (dstVal) d.value = dstVal;
}
function newLinkForm() {
  editingLinkIdx = -1;
  loadedSchema = [];
  document.getElementById('link-ed-title').textContent = t('link_new_title');
  populateNodeSelects();
  document.getElementById('le-id').value = '';
  document.getElementById('le-desc').value = '';
  document.getElementById('le-poll').value = 2000;
  document.getElementById('le-batch').value = 500;
  document.getElementById('le-conf').value = 'newest';
  document.getElementById('le-init').value = 'ask';
  document.getElementById('le-excl').value = '';
  document.getElementById('le-en').checked = true;
  document.getElementById('le-ibatch').checked = true;
  document.getElementById('schema-box').textContent = t('schema_hint_new');
  document.getElementById('link-editor').style.display = 'block';
}
function editLink(idx) {
  editingLinkIdx = idx;
  loadedSchema = [];
  const l = appCfg.links[idx];
  document.getElementById('link-ed-title').textContent = t('link_edit_title', { id: l.id });
  populateNodeSelects(l.source, l.target);
  document.getElementById('le-id').value = l.id;
  document.getElementById('le-desc').value = l.description || '';
  document.getElementById('le-poll').value = l.poll_interval_ms ?? 2000;
  document.getElementById('le-batch').value = l.batch_size ?? 500;
  document.getElementById('le-conf').value = l.conflict || 'newest';
  document.getElementById('le-init').value = l.initial_sync || 'ask';
  document.getElementById('le-excl').value = (l.exclude_tables || []).join(', ');
  document.getElementById('le-en').checked = l.enabled !== false;
  document.getElementById('le-ibatch').checked = l.use_batch_api !== false;
  renderExistingLinkRules(l);
  document.getElementById('link-editor').style.display = 'block';
}
function renderExistingLinkRules(l) {
  const box = document.getElementById('schema-box');
  if (!l.tables || l.tables.length === 0) {
    box.textContent = t('schema_hint_all');
    return;
  }
  box.innerHTML = '<div class="sub">' + esc(t('schema_hint_rules', { n: l.tables.length })) + '</div>';
}
async function loadLinkSchema() {
  const srcId = document.getElementById('le-src').value;
  if (!srcId) return toast(t('pick_src_node'), true);
  const box = document.getElementById('schema-box');
  box.textContent = t('loading_meta', { id: srcId });
  const res = await api('/api/nodes/' + encodeURIComponent(srcId) + '/schema');
  if (!res.ok) { box.textContent = 'Error: ' + (res.error || t('conn_failed')); return; }
  loadedSchema = res.tables || [];
  const curRules = {};
  if (editingLinkIdx >= 0 && appCfg.links[editingLinkIdx].tables) {
    appCfg.links[editingLinkIdx].tables.forEach(tb => curRules[tb.source_table] = tb);
  }
  const hasExplicit = Object.keys(curRules).length > 0;
  box.innerHTML = '';
  const noKey = tb => !(tb.pk_columns || []).length && !(curRules[tb.name]?.pk_columns || []).length;
  const keyless = loadedSchema.filter(noKey).map(tb => tb.name);
  if (keyless.length) {
    const w = document.createElement('div');
    w.className = 'sub';
    w.style.color = 'var(--err)';
    w.textContent = t('keyless_warn', { n: keyless.length, list: keyless.join(', ') });
    box.appendChild(w);
  }
  loadedSchema.forEach((tb, ti) => {
    const r = curRules[tb.name] || null;
    if (noKey(tb)) tb.keyless = true;
    else if (!(tb.pk_columns || []).length) tb.pk_columns = r.pk_columns; // set by hand in the file: keep it
    const checked = hasExplicit ? !!r : false;
    const div = document.createElement('div');
    div.className = 'schema-tbl';
    let colsHtml = '';
    tb.columns.filter(c => !c.computed).forEach(c => {
      const colSel = !r || !r.columns || r.columns.length === 0 || r.columns[0] === '*' || r.columns.includes(c.name);
      colsHtml += `<label class="col-chip"><input type="checkbox" class="sc-col-${ti}" value="${esc(c.name)}" ${colSel ? 'checked' : ''}> ${esc(c.name)}${c.is_pk ? ' <b>(PK)</b>' : ''}</label>`;
    });
    div.innerHTML = `
      <div class="row-between" style="margin-bottom:4px">
        <label style="font-weight:600"><input type="checkbox" class="sc-tbl" data-ti="${ti}" ${tb.keyless ? 'disabled' : checked ? 'checked' : ''}> ${esc(tb.name)} <span class="sub">(${esc(tb.keyless ? t('keyless_tag') : 'PK: ' + tb.pk_columns.join(', '))})</span></label>
        <div class="controls">
          <input class="sc-dst-${ti}" placeholder="${esc(t('ph_dst_tbl'))}" value="${esc(r?.target_table || '')}" style="width:170px">
          <select class="sc-conf-${ti}" title="${esc(t('lbl_link_conf'))}">${['', 'newest', 'one_way', 'manual'].map(c => `<option value="${c}" ${(r?.conflict || '') === c ? 'selected' : ''}>${esc(t(c ? 'opt_' + c : 'opt_from_link'))}</option>`).join('')}</select>
        </div>
      </div>
      <div class="cols-grid">${colsHtml}</div>`;
    box.appendChild(div);
  });
}
function selectAllSchemaTables(val) {
  document.querySelectorAll('.sc-tbl:not(:disabled)').forEach(cb => cb.checked = val);
}
function applyLinkForm() {
  const prev = editingLinkIdx >= 0 ? appCfg.links[editingLinkIdx] : {}; // it may have options that this form does not show
  const l = {
    ...prev,
    id: document.getElementById('le-id').value.trim(),
    description: document.getElementById('le-desc').value.trim(),
    source: document.getElementById('le-src').value,
    target: document.getElementById('le-dst').value,
    poll_interval_ms: Number(document.getElementById('le-poll').value || 2000),
    batch_size: Number(document.getElementById('le-batch').value || 500),
    conflict: document.getElementById('le-conf').value,
    initial_sync: document.getElementById('le-init').value,
    exclude_tables: document.getElementById('le-excl').value.split(',').map(s => s.trim()).filter(Boolean),
    enabled: document.getElementById('le-en').checked,
    use_batch_api: document.getElementById('le-ibatch').checked,
    tables: loadedSchema.length === 0 ? (prev.tables || []) : []
  };
  if (loadedSchema.length > 0) {
    l.tables = [];
    document.querySelectorAll('.sc-tbl').forEach(cb => {
      if (!cb.checked) return;
      const ti = Number(cb.dataset.ti);
      const tb = loadedSchema[ti];
      const cols = Array.from(document.querySelectorAll('.sc-col-' + ti)).filter(x => x.checked).map(x => x.value);
      const allNonComp = tb.columns.filter(c => !c.computed).length;
      l.tables.push({
        ...((prev.tables || []).find(x => x.source_table === tb.name) || {}),
        source_table: tb.name,
        target_table: document.querySelector('.sc-dst-' + ti).value.trim(),
        pk_columns: tb.pk_columns || [],
        columns: (cols.length === allNonComp) ? ['*'] : cols,
        conflict: document.querySelector('.sc-conf-' + ti).value
      });
    });
  }
  if (!l.id || !l.source || !l.target) return toast(t('link_req_err'), true);
  if (editingLinkIdx >= 0) appCfg.links[editingLinkIdx] = l;
  else appCfg.links.push(l);
  document.getElementById('link-editor').style.display = 'none';
  markDirty(true);
  renderConfigViews();
}
function deleteLink(idx) {
  if (!confirm(t('confirm_del_link', { id: appCfg.links[idx].id }))) return;
  appCfg.links.splice(idx, 1);
  markDirty(true);
  renderConfigViews();
}
let syncing = null;
function openSync(linkId) {
  syncing = (lastStatusData?.links || []).find(l => l.id === linkId);
  if (!syncing) return;
  const names = { source: syncing.source, target: syncing.target };
  document.getElementById('sync-title').textContent = t('sync_title', names);
  for (const k of ['text', 'replica', 'merge', 'config']) document.getElementById('sync-' + k).textContent = t('sync_' + k, names);
  document.getElementById('sync-dlg').showModal();
}
async function requestSync(mode) {
  document.getElementById('sync-dlg').close();
  await act('/api/links/' + encodeURIComponent(syncing.id) + '/sync', { mode }, t('sync_asked'));
}
// Runs an action, tells how it went and shows the new state.
async function act(path, body = {}, done = '') {
  try {
    const res = await api(path, 'POST', body);
    if (res.ok === false || res.error) toast(t('action_err', { err: res.error || t('unknown') }), true);
    else if (done) toast(done);
  } catch (e) { toast(t('action_err', { err: e.message }), true); }
  refreshAll();
}

function applyGeneralSettings() {
  appCfg.general = appCfg.general || {};
  appCfg.web = appCfg.web || {};
  appCfg.logging = appCfg.logging || {};
  appCfg.general.instance_name = document.getElementById('ge-inst').value.trim();
  appCfg.general.gc_interval_sec = Number(document.getElementById('ge-gc').value || 300);
  appCfg.general.retention_days = Number(document.getElementById('ge-ret').value || 30);
  appCfg.general.max_offline_days = Number(document.getElementById('ge-offline').value || 30);
  appCfg.general.clock_warn_sec = Number(document.getElementById('ge-cwarn').value || 2);
  appCfg.general.clock_max_sec = Number(document.getElementById('ge-cmax').value || 300);
  appCfg.general.fbclient_path = document.getElementById('ge-fbc').value.trim();
  appCfg.general.use_events = document.getElementById('ge-ev').checked;
  appCfg.web.host = document.getElementById('we-host').value.trim();
  appCfg.web.port = Number(document.getElementById('we-port').value || 8090);
  const wlang = document.getElementById('we-lang').value || 'auto';
  appCfg.web.language = wlang;
  if (wlang === 'en' || wlang === 'es') localStorage.setItem('petrelmesh_lang', wlang);
  else localStorage.removeItem('petrelmesh_lang');
  appCfg.logging.level = document.getElementById('lg-lvl').value;
  appCfg.logging.dir = document.getElementById('lg-dir').value.trim();
  currentLang = resolveLang();
  applyTranslations();
  saveConfig();
}

async function refreshLogs() {
  if (document.getElementById('log-pause').checked) return;
  const data = await api('/api/logs');
  const q = (document.getElementById('log-filter').value || '').toLowerCase();
  const lines = (data.lines || []).filter(l => !q || l.toLowerCase().includes(q));
  const box = document.getElementById('logs-box');
  box.textContent = lines.join('\n');
  box.scrollTop = box.scrollHeight;
}
)HTML"

R"HTML(
function renderMonitorViews() {
  if (lastStatusData) {
    const data = lastStatusData;
    document.getElementById('inst').textContent = '· ' + (data.instance || '');
    const links = data.links || [];
    let active = 0, pending = 0, applied = 0, owed = 0, open = 0;
    const tb = document.getElementById('links-body');
    tb.innerHTML = '';
    for (const l of links) {
      if (l.state === 'RUNNING') active++;
      pending += l.pending; applied += l.applied; owed += l.owed; open += l.open_conflicts;
      const decide = l.state === 'NEEDS_DECISION';
      const toggle = l.state === 'PAUSED' ? 'resume' : 'pause';
      const button = (action, label, tip, primary, more = '') =>
        `<button class="sm ${primary ? 'primary' : ''}" title="${esc(t(tip))}" data-action="${action}" data-id="${esc(l.id)}" ${more}>${esc(t(label))}</button>`;
      const tr = document.createElement('tr');
      tr.innerHTML = `
        <td><strong>${esc(l.id)}</strong><div class="sub">${esc(l.description)}</div></td>
        <td>${esc(l.source)} → ${esc(l.target)}</td>
        <td class="mono">${esc(l.source_engine || '?')} → ${esc(l.target_engine || '?')}</td>
        <td class="state">${badgeFor(l.state)}${decide ? `<div class="sub">${esc(t('note_decision', l))}</div>` : ''}</td>
        <td class="mono">${l.pending}</td>
        <td class="mono">${l.owed}</td>
        <td class="mono">${l.applied}</td>
        <td class="mono">${l.conflicts}</td>
        <td class="mono">${(l.last_batch_ms || 0).toFixed(1)} ms</td>
        <td class="wrap sub">${esc(l.last_error)}</td>
        <td>${button('link', 'btn_' + toggle, 'tip_' + toggle, toggle === 'resume', `data-act="${toggle}"`)}
            ${button('link', 'btn_wake', 'tip_wake', false, 'data-act="wake"')}
            ${button('sync', decide ? 'btn_decide' : 'btn_sync', 'tip_sync', decide)}</td>`;
      tb.appendChild(tr);
    }
    if (links.length === 0) {
      tb.innerHTML = `<tr><td colspan="11" class="sub">${esc(t('empty_links'))}</td></tr>`;
    }
    document.getElementById('k-active').textContent = active + ' / ' + links.length;
    document.getElementById('k-pending').textContent = pending;
    document.getElementById('k-applied').textContent = applied;
    document.getElementById('k-owed').textContent = owed;
    document.getElementById('k-conf').textContent = open;

    const nb = document.getElementById('nodes-body');
    nb.innerHTML = '';
    for (const n of (data.nodes || [])) {
      const off = Math.abs(n.clock_error_ms) / 1000, limits = data.clock_limits || {};
      const clock = off < 1 ? t('clock_ok') : (n.clock_error_ms > 0 ? '+' : '-') + off.toFixed(1) + ' s';
      const cls = off >= (limits.max ?? 300) ? 'b-err' : off >= (limits.warn ?? 2) ? 'b-warn' : 'b-muted';
      const tr = document.createElement('tr');
      tr.innerHTML = `
        <td><strong>${esc(n.id)}</strong></td><td class="mono">${esc(n.engine || '?')}</td>
        <td><span class="badge ${n.connected ? 'b-ok' : 'b-err'}">${esc(t(n.connected ? 'st_connected' : 'st_disconnected'))}</span></td>
        <td>${n.connected ? `<span class="badge ${cls}">${esc(clock)}</span>` : '-'}</td>
        <td>${n.connected ? esc(t(n.events ? 'by_events' : 'by_polling')) : '-'}</td>
        <td class="wrap sub">${esc(n.last_error)}</td>`;
      nb.appendChild(tr);
    }
    if ((data.nodes || []).length === 0) nb.innerHTML = `<tr><td colspan="6" class="sub">${esc(t('empty_mon_nodes'))}</td></tr>`;
  }

  if (lastOwedData) {
    const items = lastOwedData.items || [], ob = document.getElementById('owed-body');
    document.getElementById('owed-all').style.display = items.length ? '' : 'none';
    ob.innerHTML = items.length ? '' : `<tr><td colspan="9" class="sub">${esc(t('empty_owed'))}</td></tr>`;
    items.forEach((o, i) => {
      const tr = document.createElement('tr');
      tr.innerHTML = `
        <td>${esc(o.node)}</td><td>${esc(o.link)}</td><td class="mono">${esc(o.table)}</td><td class="mono wrap">${esc(o.key)}</td>
        <td class="wrap">${esc(o.error || t('row_busy'))}</td><td class="mono">${o.attempts}</td><td>${esc(when(o.since_ms))}</td><td>${esc(when(o.next_ms))}</td>
        <td><button class="sm" data-action="owed" data-idx="${i}">${esc(t('btn_retry'))}</button></td>`;
      ob.appendChild(tr);
    });
  }

  if (lastConfData) {
    const items = lastConfData.items || [], cb = document.getElementById('conf-body');
    cb.innerHTML = items.length ? '' : `<tr><td colspan="7" class="sub">${esc(t('empty_conf'))}</td></tr>`;
    items.forEach((c, i) => {
      const tr = document.createElement('tr');
      const buttons = (c.status === 'O' ? `<button class="sm primary" title="${esc(t('tip_accept'))}" data-action="conflict" data-idx="${i}" data-act="resolve">${esc(t('btn_accept'))}</button> ` : '') +
        (c.status !== 'R' ? `<button class="sm" title="${esc(t('tip_restore'))}" data-action="conflict" data-idx="${i}" data-act="restore">${esc(t('btn_restore'))}</button>` : '');
      tr.innerHTML = `
        <td>${esc(c.node)}</td><td class="mono">${esc(c.table)}</td><td class="mono wrap">${esc(c.key)}</td>
        <td class="wrap">${esc(t('edit_of', { node: c.winner || t('another_node'), when: when(c.won_ms) }))}</td>
        <td class="wrap"><div class="mono">${esc(c.lost_row || t('a_deletion'))}</div><div class="sub">${esc(when(c.lost_ms))}</div></td>
        <td><span class="badge ${c.status === 'O' ? 'b-warn' : 'b-muted'}">${esc(t('st_conf_' + c.status))}</span></td>
        <td>${buttons}</td>`;
      cb.appendChild(tr);
    });
  }
}

async function refreshAll() {
  try {
    lastStatusData = await api('/api/status');
    [lastOwedData, lastConfData] = await Promise.all([api('/api/owed'), api('/api/conflicts')]);
    renderMonitorViews();
    if (document.getElementById('tab-logs').classList.contains('active')) refreshLogs();
  } catch (e) { console.error(e); }
}

document.addEventListener('click', ev => {
  const btn = ev.target.closest('button[data-action]');
  if (!btn) return;
  const { action, id } = btn.dataset;
  if (action === 'sync') openSync(id);
  else if (action === 'link') act('/api/links/' + encodeURIComponent(id) + '/' + btn.dataset.act);
  else if (action === 'owed-all') act('/api/owed/retry-all');
  else if (action === 'owed') {
    const { node, link, table_number, key_hex } = lastOwedData.items[btn.dataset.idx];
    act('/api/owed/retry', { node, link, table_number, key_hex });
  } else if (action === 'conflict') {
    const c = lastConfData.items[btn.dataset.idx];
    if (btn.dataset.act === 'restore' && !confirm(t('confirm_restore', { node: c.node }))) return;
    act('/api/conflicts/' + encodeURIComponent(c.node) + '/' + c.id + '/' + btn.dataset.act);
  }
});

applyTranslations();
const initHash = (location.hash || '#monitor').slice(1);
if (['monitor', 'nodes', 'links', 'settings', 'logs'].includes(initHash)) switchTab(initHash);
loadConfig();
refreshAll();
setInterval(refreshAll, 3000);
</script>
</body>
</html>
)HTML";

} // namespace petrelmesh
