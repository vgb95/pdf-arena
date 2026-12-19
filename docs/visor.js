// Visor de resultados de la arena. Los datos están en datos.js (los genera `python3 medir/arena.py web`).
'use strict';

const A = window.ARENA;
const $ = (sel, el = document) => el.querySelector(sel);
const esc = s => String(s ?? '').replace(/[&<>"']/g, c => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[c]));

// ------------------------------------------------------------------ formatos (los mismos que medir/arena.py)

const coma = (x, dec) => x.toFixed(dec).replace('.', ',');
const miles = n => String(n).replace(/\B(?=(\d{3})+(?!\d))/g, '.');

function fmtS(s) {
  if (s < 0.001) return '< 1 ms';
  if (s < 1) return `${Math.round(s * 1000)} ms`;
  if (s < 59.95) return `${coma(s, 1)} s`;
  const t = Math.round(s);
  return `${Math.floor(t / 60)} min ${t % 60} s`;
}
const fmtMB = mb => (mb < 1000 ? `${Math.round(mb)} MB` : `${coma(mb / 1024, 1)} GB`);
const fmtLim = lim => (lim % 60 === 0 ? `> ${lim / 60} min` : `> ${lim} s`);
function fmtPeso(b) {
  if (b == null) return '';
  if (b < 2 ** 20) return `${Math.round(b / 1024)} KB`;
  if (b < 2 ** 30) return `${Math.round(b / 2 ** 20)} MB`;
  return `${coma(b / 2 ** 30, 1)} GB`;
}
function fmtDif(d) {
  if (d == null) return '';
  if (d === 0) return '0';
  return d < 0.1 ? coma(d, 3) : coma(d, 2);
}

// Barra en escala logarítmica, de 1 ms (o 10 MB) al límite.
const barraLog = (v, min, max) => {
  const w = Math.max(0.02, Math.min(1, Math.log(v / min) / Math.log(max / min)));
  return `<span class="barra" aria-hidden="true"><i style="width:${(w * 100).toFixed(1)}%"></i></span>`;
};

// ------------------------------------------------------------------ estado

const SESIONES = A.pruebas.flatMap(p => p.sesiones.map(s => ({ ...s, pdf: p.id })));
const nombreLector = Object.fromEntries(A.lectores.map(l => [l.id, l.nombre]));
// Nombre del lector y, si lo aportó alguien a la arena, su autor con enlace a GitHub
// (o a X, si el autor viene como '@usuario': hay quien prefiere no dar su GitHub).
const enlaceAutor = a => a.startsWith('@')
  ? `https://x.com/${encodeURIComponent(a.slice(1))}` : `https://github.com/${encodeURIComponent(a)}`;
const conAutor = l => esc(l.nombre) + (l.autor
  ? ` <a class="autor" href="${enlaceAutor(l.autor)}" target="_blank" rel="noopener">(${esc(l.autor)})</a>` : '');
// Lectores con emoji (ver EMOJI en medir/arena.py): cada celda de resultados lleva el emoji, y el valor medido va en el título.
const plano = h => { const e = document.createElement('div'); e.innerHTML = h; return e.textContent.trim(); };
const celdaEmoji = (l, titulo = '', css = 'centro') =>
  `<td class="${css} emoji" title="${esc(titulo === '—' ? 'sin medir' : titulo)}"><span role="img" aria-label="caca">${esc(l.emoji)}</span></td>`;
const res = (l, pdf, ses) => A.resultados[`${l}:${pdf}:${ses}`];
const titulo = s => (s.id === 'zoom' ? 'p. 2 × 10²⁰' : `p. ${miles(s.pagina)}`);

const CLAVE = 'pdf-arena.ocultos';
let ocultos = new Set();
try { ocultos = new Set(JSON.parse(localStorage.getItem(CLAVE) || '[]')); } catch (_) { /* sin almacenamiento */ }
const guardar = () => { try { localStorage.setItem(CLAVE, JSON.stringify([...ocultos])); } catch (_) { /* nada */ } };
const visibles = () => A.lectores.filter(l => !ocultos.has(l.id));

let metrica = 'pagina';
const orden = {}; // por tabla: { col, asc }

// ------------------------------------------------------------------ celdas

// Un paso (abrir o dibujar): clase css, html y clave para ordenar.
function paso(r, cual) {
  if (!r) return { css: 'lim', html: '—', clave: 4e9 };
  const clase = cual === 'abrir' ? r.clase_abrir : r.clase;
  const s = cual === 'abrir' ? r.abrir : r.pagina;
  const motivo = cual === 'abrir' ? r.motivo_abrir : r.motivo;
  if (clase === 'ok') return { css: '', html: fmtS(s), clave: s, ok: true, s };
  if (clase === 'limite') return { css: 'lim', html: fmtLim(r.limite), clave: 2e9 };
  return {
    css: 'na', motivo,
    html: `<span class="etiqueta-na" title="${esc(motivo)}">N/A</span>${s != null ? ` <span class="lim">(${fmtS(s)})</span>` : ''}`,
    clave: 1e9 + (s ?? 5e8),
  };
}

function acumulado(r, cual) {
  if (!r) return { css: 'lim', html: '—', clave: 4e9 };
  const v = cual === 'cpu' ? r.cpu : r.rss_mb;
  const txt = cual === 'cpu' ? fmtS(v) : fmtMB(v);
  return { css: r.cortado ? 'lim' : '', html: (r.cortado ? '≥ ' : '') + txt, clave: v, ok: r.clase === 'ok', v };
}

const METRICAS = {
  pagina: { nombre: 'Dibujar', celda: r => paso(r, 'pagina') },
  abrir: { nombre: 'Abrir', celda: r => paso(r, 'abrir') },
  rss_mb: { nombre: 'Memoria', celda: r => acumulado(r, 'rss_mb') },
  cpu: { nombre: 'CPU', celda: r => acumulado(r, 'cpu') },
};

function cabeceraOrdenable(id, col, texto, css = '') {
  const o = orden[id];
  const sort = o && o.col === col ? (o.asc ? 'ascending' : 'descending') : 'none';
  return `<th class="${css}" aria-sort="${sort}" scope="col"><button class="ordena" data-tabla="${id}" data-col="${col}">${texto}</button></th>`;
}

function ordenar(id, filas, porDefecto) {
  const o = orden[id] || porDefecto;
  const signo = o.asc ? 1 : -1;
  return filas.slice().sort((a, b) => {
    const x = a.claves[o.col], y = b.claves[o.col];
    if (typeof x === 'string') return signo * x.localeCompare(y, 'es');
    return signo * (x - y) || a.indice - b.indice;
  });
}

function mini(src, r, lector, sesion, extra = '') {
  if (!src) return `<span class="sin-imagen">sin imagen</span>`;
  const na = r && r.clase === 'na' ? ' na' : '';
  return `<button class="mini${na}${extra}" data-lector="${esc(lector)}" data-pdf="${esc(sesion.pdf)}" data-ses="${esc(sesion.id)}" aria-label="Ver lo que dibujó ${esc(nombreLector[lector] || lector)}"><img src="${esc(src)}" alt="" loading="lazy"></button>`;
}

// ------------------------------------------------------------------ secciones

function seccionResumen() {
  const ls = visibles();
  const id = `resumen:${metrica}`;
  const m = METRICAS[metrica];
  const filas = ls.map((l, indice) => {
    const celdas = SESIONES.map(s => m.celda(res(l.id, s.pdf, s.id)));
    const bien = SESIONES.filter(s => (res(l.id, s.pdf, s.id) || {}).clase === 'ok').length;
    const claves = { lector: l.nombre, bien: -bien };
    celdas.forEach((c, i) => { claves[`s${i}`] = c.clave; });
    // Desempate del orden por defecto: suma de lo que tarda en lo que dibuja bien.
    claves.bien = -bien * 1e7 + SESIONES.reduce((t, s) => { const r = res(l.id, s.pdf, s.id); return t + (r && r.clase === 'ok' ? r.pagina : 0); }, 0);
    return { l, celdas, bien, claves, indice };
  });
  // La mejor celda de cada columna, entre los que dibujan bien.
  const mejor = SESIONES.map((s, i) => {
    const vals = filas.map(f => f.celdas[i]).filter(c => c.ok).map(c => c.s ?? c.v);
    return vals.length ? Math.min(...vals) : null;
  });
  const ordenadas = ordenar(id, filas, { col: 'bien', asc: true });
  const cab2 = SESIONES.map((s, i) => {
    const p = A.pruebas.find(x => x.id === s.pdf);
    return p.sesiones.length === 1 ? '' : cabeceraOrdenable(id, `s${i}`, titulo(s));
  }).join('');
  const cuerpo = ordenadas.map(f => `<tr>
      <td class="izq lector fija">${conAutor(f.l)}</td>
      ${f.l.emoji ? celdaEmoji(f.l, `${f.bien}/${SESIONES.length}`, 'bien') : `<td class="bien">${f.bien}/${SESIONES.length}</td>`}
      ${f.celdas.map((c, i) => {
        if (f.l.emoji) return celdaEmoji(f.l, c.css === 'na' ? `N/A: ${c.motivo}` : plano(c.html));
        const v = c.s ?? c.v;
        const best = c.ok && mejor[i] != null && v === mejor[i] ? ' mejor' : '';
        // En la matriz, los N/A llevan la etiqueta y, si terminó, el tiempo entre paréntesis debajo; el motivo va en el título.
        if (c.css === 'na') {
          const r = res(f.l.id, SESIONES[i].pdf, SESIONES[i].id);
          const s = metrica === 'abrir' ? r.abrir : r.pagina;
          const t = s != null ? `<br><span class="lim">(${fmtS(s)})</span>` : '';
          return `<td class="na" title="${esc(c.motivo)}"><span class="etiqueta-na">N/A</span>${t}</td>`;
        }
        return `<td class="${c.css}${best}">${c.html}</td>`;
      }).join('')}
    </tr>`).join('');

  // En las sesiones únicas la cabecera ordenable va en la primera fila (rowspan).
  const cab1Ord = A.pruebas.map(p => {
    if (p.sesiones.length > 1) return `<th scope="colgroup" colspan="${p.sesiones.length}" class="centro"><a href="#${p.id}">${p.id}</a></th>`;
    const i = SESIONES.findIndex(s => s.pdf === p.id);
    const o = orden[id];
    const sort = o && o.col === `s${i}` ? (o.asc ? 'ascending' : 'descending') : 'none';
    return `<th scope="col" rowspan="2" aria-sort="${sort}"><a href="#${p.id}">${p.id}</a><br><button class="ordena" data-tabla="${id}" data-col="s${i}">p. 1</button></th>`;
  }).join('');

  const leyendas = {
    pagina: 'Tiempo desde que el documento está abierto hasta que la página está dibujada.',
    abrir: 'Tiempo hasta que el lector sabe cuántas páginas tiene el documento.',
    rss_mb: 'Lo máximo que ocupa el proceso en RAM (RSS) entre abrir y dibujar.',
    cpu: 'Tiempo de CPU (usuario + sistema) entre abrir y dibujar. Si es mayor que el tiempo real, el lector usa varios núcleos.',
  };

  return `
    <h1>Resultados</h1>
    <p class="meta">Ronda del ${esc(A.actualizado)} · ${A.lectores.length} lectores · ${esc(A.maquina)} · semilla <code>${A.semilla}</code></p>
    <div class="entrada">
      <p>Cada prueba arranca el lector en un proceso nuevo, abre uno de los PDFs y dibuja una página con el lado mayor a ${A.lado} px.
      Si no ha terminado en ${fmtLim(A.limite).slice(2)}, se corta; también si pasa de ${A.memoria_gb} GB de memoria.
      Cada ronda usa PDFs recién escritos con una semilla nueva: el dibujo y la dificultad son los mismos, pero cambia cómo están escritos. Reconocer el fichero no sirve: hay que entenderlo.</p>
      <p>«Bien» cuenta las pruebas que el lector termina y dibuja bien. Terminar sin error no es dibujar bien: mira <a href="#dibujos">lo que dibuja cada uno</a>.</p>
    </div>
    <div class="selector" role="group" aria-label="Qué mostrar">
      ${Object.entries(METRICAS).map(([k, v]) => `<button type="button" data-metrica="${k}" aria-pressed="${k === metrica}">${v.nombre}</button>`).join('')}
    </div>
    <p class="meta">${leyendas[metrica]}</p>
    ${ls.length ? `<div class="desliza"><table class="resumen">
      <thead>
        <tr>${cabeceraOrdenable(id, 'lector', 'Lector', 'izq fija').replace('scope="col"', 'scope="col" rowspan="2"')}${cabeceraOrdenable(id, 'bien', 'Bien').replace('scope="col"', 'scope="col" rowspan="2"')}${cab1Ord}</tr>
        <tr>${cab2}</tr>
      </thead>
      <tbody>${cuerpo}</tbody>
    </table></div>` : sinLectores()}
    ${leyenda()}`;
}

function leyenda() {
  return `<ul class="leyenda">
    <li><span class="etiqueta-na">N/A</span> falla o dibuja mal (el motivo, al pasar el ratón o en la página de la prueba)</li>
    <li><span class="lim">&gt; 5 min</span> no terminó a tiempo</li>
    <li><span class="lim">≥</span> se cortó y el valor siguió creciendo hasta ese momento</li>
    <li><span class="lim">—</span> sin medir</li>
    <li><span style="color:var(--mejor);font-weight:650">verde</span> el mejor entre los que dibujan bien</li>
  </ul>`;
}

const sinLectores = () => `<p class="meta">No hay ningún lector seleccionado. Elige alguno en la barra lateral.</p>`;

function seccionPrueba(p) {
  const ls = visibles();
  const bloques = p.sesiones.map(s => {
    const ses = { ...s, pdf: p.id };
    const id = `${p.id}:${s.id}`;
    const conRef = !!s.referencia;
    const filas = ls.map((l, indice) => {
      const r = res(l.id, p.id, s.id);
      const pag = paso(r, 'pagina'), abr = paso(r, 'abrir');
      const cpu = acumulado(r, 'cpu'), mem = acumulado(r, 'rss_mb');
      const dif = r && r.dif != null ? r.dif : null;
      return { l, r, pag, abr, cpu, mem, dif, indice,
        claves: { lector: l.nombre, pagina: pag.clave, abrir: abr.clave, cpu: cpu.clave, rss: mem.clave, dif: dif ?? 1e9 } };
    });
    const min = f => { const v = filas.map(f).filter(x => x != null); return v.length ? Math.min(...v) : null; };
    const mPag = min(f => (f.pag.ok ? f.pag.s : null));
    const mAbr = min(f => (f.abr.ok ? f.abr.s : null));
    const mCpu = min(f => (f.pag.ok && !f.r.cortado ? f.r.cpu : null));
    const mMem = min(f => (f.pag.ok && !f.r.cortado ? f.r.rss_mb : null));
    const mDif = min(f => f.dif);
    const ordenadas = ordenar(id, filas, { col: 'pagina', asc: true });
    const lim = A.limite;
    const cuerpo = ordenadas.map(f => {
      const r = f.r;
      if (f.l.emoji) {
        const t = x => (x.motivo ? `${plano(x.html)}: ${x.motivo}` : plano(x.html));
        return `<tr>
        <td class="izq lector">${conAutor(f.l)}${f.l.nota ? `<small>${esc(f.l.nota)}</small>` : ''}</td>
        ${celdaEmoji(f.l, !r ? 'sin medir' : r.imagen ? 'tiene imagen, pero no se enseña' : 'sin imagen')}
        ${celdaEmoji(f.l, t(f.pag))}${celdaEmoji(f.l, t(f.abr))}${celdaEmoji(f.l, plano(f.cpu.html))}${celdaEmoji(f.l, plano(f.mem.html))}
        ${conRef ? celdaEmoji(f.l, plano(fmtDif(f.dif))) : ''}
      </tr>`;
      }
      const celdaPag = f.pag.ok
        ? `<td class="${f.pag.s === mPag ? 'mejor' : ''}">${f.pag.html}${barraLog(Math.max(f.pag.s, 0.001), 0.001, lim)}</td>`
        : `<td class="${f.pag.css}">${f.pag.html}${f.pag.motivo ? `<span class="motivo">${esc(f.pag.motivo)}</span>` : ''}</td>`;
      const celdaAbr = f.abr.ok
        ? `<td class="${f.abr.s === mAbr ? 'mejor' : ''}">${f.abr.html}</td>`
        : `<td class="${f.abr.css}"${f.abr.motivo ? ` title="${esc(f.abr.motivo)}"` : ''}>${f.abr.html}</td>`;
      const best = (cond) => (cond ? ' mejor' : '');
      return `<tr>
        <td class="izq lector">${conAutor(f.l)}${f.l.nota ? `<small>${esc(f.l.nota)}</small>` : ''}</td>
        <td class="centro">${r ? mini(r.imagen, r, f.l.id, ses) : '<span class="sin-imagen">sin medir</span>'}</td>
        ${celdaPag}
        ${celdaAbr}
        <td class="${f.cpu.css}${best(r && f.pag.ok && !r.cortado && r.cpu === mCpu)}">${f.cpu.html}</td>
        <td class="${f.mem.css}${best(r && f.pag.ok && !r.cortado && r.rss_mb === mMem)}">${f.mem.html}${r ? barraLog(Math.max(r.rss_mb, 10), 10, A.memoria_gb * 1024) : ''}</td>
        ${conRef ? `<td class="${best(f.dif != null && f.dif === mDif)}">${fmtDif(f.dif)}</td>` : ''}
      </tr>`;
    }).join('');
    const refFig = conRef
      ? `<figure class="referencia"><button class="ver-ref" data-src="${esc(s.referencia)}" data-titulo="${esc(`${p.id}, ${s.titulo.toLowerCase()}: respuesta correcta`)}"><img src="${esc(s.referencia)}" alt="Respuesta correcta de ${esc(p.id)}, ${esc(s.titulo.toLowerCase())}"></button>
          <figcaption>Respuesta correcta, calculada sin ningún lector de PDF (<a href="${esc(A.repo)}/blob/main/medir/referencia.py">medir/referencia.py</a>).</figcaption></figure>`
      : `<figure class="referencia"><div class="vacia">La respuesta correcta no se puede calcular sin un lector.</div>
          <figcaption>Compara a ojo: lo normal es que los que dibujan bien se parezcan entre sí.</figcaption></figure>`;
    return `
      ${p.sesiones.length > 1 ? `<h2 id="${p.id}-${s.id}">${esc(s.titulo)}</h2>` : '<h2>Resultados</h2>'}
      <p class="meta">${esc(s.texto)}</p>
      <div class="sesion">
        ${refFig}
        ${ls.length ? `<div class="desliza"><table>
          <thead><tr>
            ${cabeceraOrdenable(id, 'lector', 'Lector', 'izq')}
            <th scope="col" class="centro">Dibujo</th>
            ${cabeceraOrdenable(id, 'pagina', 'Dibujar')}
            ${cabeceraOrdenable(id, 'abrir', 'Abrir')}
            ${cabeceraOrdenable(id, 'cpu', 'CPU')}
            ${cabeceraOrdenable(id, 'rss', 'Memoria')}
            ${conRef ? cabeceraOrdenable(id, 'dif', '<span title="Diferencia media por canal con la respuesta correcta, de 0 a 255">Diferencia</span>') : ''}
          </tr></thead>
          <tbody>${cuerpo}</tbody>
        </table></div>` : sinLectores()}
      </div>`;
  }).join('');
  const generar = `python3 generar.py ${p.id} --semilla ${A.semilla}`;
  return `
    <h1 class="fichero">${esc(p.id)}</h1>
    <p class="meta"><code>${esc(p.fichero)}</code>${p.peso ? ` · ${fmtPeso(p.peso)}` : ''} · para generarlo: <code>${esc(generar)}</code></p>
    <p class="entrada">${p.descripcion}</p>
    ${bloques}
    ${leyenda()}
    <p class="meta">«Dibujar» va del documento abierto a la página dibujada; «Abrir», hasta que el lector sabe cuántas páginas tiene. CPU y memoria cuentan todo el proceso. La barra de «Dibujar» va en escala logarítmica, de 1 ms a ${fmtLim(A.limite).slice(2)}, y la de memoria de 10 MB a ${A.memoria_gb} GB.</p>`;
}

function seccionDibujos() {
  const ls = visibles();
  const cab = SESIONES.map(s => `<th scope="col" class="izq"><a href="#${s.pdf}">${s.pdf}</a><br><span class="lim">${titulo(s)}</span></th>`).join('');
  const ref = SESIONES.map(s => `<td>${s.referencia
    ? `<button class="mini ver-ref" data-src="${esc(s.referencia)}" data-titulo="${esc(`${s.pdf}, ${titulo(s)}: respuesta correcta`)}"><img src="${esc(s.referencia)}" alt="" loading="lazy"></button>`
    : '<span class="sin-imagen">no calculable</span>'}</td>`).join('');
  const filas = ls.map(l => `<tr><td class="izq lector fija">${conAutor(l)}</td>${SESIONES.map(s => {
    const r = res(l.id, s.pdf, s.id);
    if (l.emoji) return celdaEmoji(l, !r ? 'sin medir' : r.clase === 'limite' ? fmtLim(r.limite) : r.clase === 'na' ? `N/A: ${r.motivo || ''}` : 'terminó');
    if (!r) return '<td><span class="sin-imagen">sin medir</span></td>';
    if (r.imagen) return `<td>${mini(r.imagen, r, l.id, s)}</td>`;
    const p = paso(r, 'pagina');
    const txt = r.clase === 'limite' ? fmtLim(r.limite) : `N/A: ${r.motivo || ''}`;
    return `<td><span class="sin-imagen${p.css === 'na' ? ' na' : ''}" title="${esc(txt)}">${esc(txt.length > 70 ? txt.slice(0, 68) + '…' : txt)}</span></td>`;
  }).join('')}</tr>`).join('');
  return `
    <h1>Lo que dibuja cada lector</h1>
    <p class="entrada">Terminar sin error no es dibujar bien. Cada miniatura es lo que devolvió el lector; las de borde rojo son N/A. La primera fila es la respuesta correcta, en los PDFs en los que se puede calcular sin ningún lector. La especificación permite pintar entero todo píxel que una figura toque, así que el disco macizo del <code>ovillo</code> y las líneas continuas de los <code>guiones</code> se dan por buenos en los lectores que siguen siempre esa regla. Pulsa una miniatura para verla grande junto a la respuesta correcta.</p>
    ${ls.length ? `<div class="desliza"><table class="galeria">
      <thead><tr><th scope="col" class="izq fija">Lector</th>${cab}</tr></thead>
      <tbody><tr class="correcta"><td class="izq lector fija">Respuesta correcta</td>${ref}</tr>${filas}</tbody>
    </table></div>` : sinLectores()}`;
}

function seccionMetodo() {
  const distintas = A.lectores.filter(l => l.semilla != null && l.semilla !== A.semilla);
  return `
    <h1>Cómo se mide</h1>
    <div class="entrada">
      <p>En un ${esc(A.maquina)}. Cada prueba arranca el lector en un proceso nuevo, abre el PDF y dibuja una página con el lado mayor a ${A.lado} px. Si no ha terminado en ${fmtLim(A.limite).slice(2)}, se corta, y se conserva lo que haya dado tiempo a medir. También se corta si pasa de ${A.memoria_gb} GB de memoria. Se mide una prueba cada vez, sin nada más en paralelo. Con más zoom, todo empeora.</p>
      <p>Cada ronda usa PDFs recién escritos con una semilla nueva, que no se conoce hasta que se publican los resultados: la de esta ronda es <code>${A.semilla}</code>${distintas.length ? ` (medidos aparte: ${distintas.map(l => `${esc(l.nombre)}, ${l.semilla}`).join('; ')})` : ''}. El dibujo y la dificultad son siempre los mismos, pero cambian los nombres, el orden, los operadores y los números con los que está escrito. Adaptar un lector a una semilla concreta, o a la forma en que escribe <code>generar.py</code>, es hacer trampas.</p>
      <p>Un N/A significa que el lector falla o dibuja la página mal. Las páginas de un solo color se detectan solas; los dibujos erróneos se miran a ojo y se anotan, con el motivo, en <a href="${esc(A.repo)}/blob/main/medir/veredictos.json">medir/veredictos.json</a>. Donde se puede calcular la respuesta correcta, la columna «Diferencia» da la diferencia media por canal (de 0 a 255) con lo que dibujó cada lector.</p>
      ${A.metodo}
    </div>`;
}

// ------------------------------------------------------------------ barra lateral y navegación

function pintarLateral() {
  $('#ronda').innerHTML = `Ronda del ${esc(A.actualizado)} · semilla ${A.semilla}`;
  $('#enlace-repo').href = A.repo;
  $('#secciones').innerHTML = `
    <a href="#resumen">Resumen</a>
    <a href="#dibujos">Lo que dibuja cada uno</a>
    <span class="grupo">Pruebas</span>
    ${A.pruebas.map(p => `<a class="sub" href="#${p.id}">${p.id}</a>`).join('')}
    <span class="grupo">Más</span>
    <a href="#metodo">Cómo se mide</a>`;
  $('#lectores').innerHTML = A.lectores.map(l => `<li><label>
      <input type="checkbox" value="${esc(l.id)}" ${ocultos.has(l.id) ? '' : 'checked'}>
      <span>${esc(l.nombre)}${l.nota ? `<small>${esc(l.nota)}</small>` : ''}</span>
    </label></li>`).join('');
}

function seccionActual() {
  const h = decodeURIComponent(location.hash.slice(1));
  const base = h.split('-')[0];
  if (['resumen', 'dibujos', 'metodo'].includes(base)) return base;
  return A.pruebas.some(p => p.id === base) ? base : 'resumen';
}

function pintar(volverArriba = false) {
  const sec = seccionActual();
  const p = A.pruebas.find(x => x.id === sec);
  const main = $('#contenido');
  main.innerHTML = sec === 'dibujos' ? seccionDibujos()
    : sec === 'metodo' ? seccionMetodo()
    : p ? seccionPrueba(p) : seccionResumen();
  document.querySelectorAll('#secciones a').forEach(a => {
    if (a.getAttribute('href') === `#${sec}`) a.setAttribute('aria-current', 'page');
    else a.removeAttribute('aria-current');
  });
  document.title = `${p ? p.id : sec === 'dibujos' ? 'Lo que dibuja cada lector' : sec === 'metodo' ? 'Cómo se mide' : 'Resultados'} · PDF arena`;
  if (volverArriba) {
    const ancla = location.hash.includes('-') ? document.getElementById(decodeURIComponent(location.hash.slice(1))) : null;
    if (ancla) ancla.scrollIntoView();
    else window.scrollTo(0, 0);
  }
}

// ------------------------------------------------------------------ visor de imágenes

function abrirVisor(tituloTxt, imagenes, motivo) {
  const d = $('#visor');
  d.innerHTML = `
    <div class="visor-cab"><h3 id="visor-titulo">${esc(tituloTxt)}</h3><button type="button" data-cerrar>Cerrar</button></div>
    <div class="visor-imgs">${imagenes.map(([src, pie]) => `<figure><img src="${esc(src)}" alt="${esc(pie)}"><figcaption>${esc(pie)}</figcaption></figure>`).join('')}</div>
    ${motivo ? `<p class="visor-motivo"><strong>N/A:</strong> ${esc(motivo)}</p>` : ''}`;
  d.showModal();
}

// ------------------------------------------------------------------ eventos

document.addEventListener('click', ev => {
  const t = ev.target.closest('button, a');
  if (!t) return;
  if (t.matches('[data-metrica]')) { metrica = t.dataset.metrica; pintar(); return; }
  if (t.matches('button.ordena')) {
    const { tabla, col } = t.dataset;
    const o = orden[tabla];
    orden[tabla] = o && o.col === col ? { col, asc: !o.asc } : { col, asc: true };
    pintar();
    return;
  }
  if (t.matches('.mini[data-lector]')) {
    const { lector, pdf, ses } = t.dataset;
    const r = res(lector, pdf, ses);
    const s = SESIONES.find(x => x.pdf === pdf && x.id === ses);
    const imgs = [[r.imagen, nombreLector[lector]]];
    if (s.referencia) imgs.push([s.referencia, 'Respuesta correcta']);
    const extra = r.clase === 'ok' ? ` · ${fmtS(r.pagina)}` : '';
    abrirVisor(`${nombreLector[lector]} · ${pdf}, ${titulo(s)}${extra}`, imgs, r.clase === 'na' ? r.motivo : null);
    return;
  }
  if (t.matches('.ver-ref')) { abrirVisor(t.dataset.titulo, [[t.dataset.src, 'Respuesta correcta']]); return; }
  if (t.matches('[data-cerrar]')) { $('#visor').close(); return; }
  if (t.id === 'todos') { ocultos.clear(); guardar(); pintarLateral(); pintar(); return; }
  if (t.id === 'ninguno') { A.lectores.forEach(l => ocultos.add(l.id)); guardar(); pintarLateral(); pintar(); return; }
  if (t.id === 'boton-menu') {
    const abierto = $('#lateral').classList.toggle('abierto');
    t.setAttribute('aria-expanded', abierto);
    return;
  }
  if (t.matches('#secciones a') && $('#lateral').classList.contains('abierto')) {
    $('#lateral').classList.remove('abierto');
    $('#boton-menu').setAttribute('aria-expanded', 'false');
  }
});

// Cerrar el visor al pulsar fuera de él.
$('#visor').addEventListener('click', ev => { if (ev.target === ev.currentTarget) ev.currentTarget.close(); });

$('#lectores').addEventListener('change', ev => {
  const c = ev.target;
  if (c.checked) ocultos.delete(c.value); else ocultos.add(c.value);
  guardar();
  pintar();
});

window.addEventListener('hashchange', () => pintar(true));

pintarLateral();
pintar(true);
