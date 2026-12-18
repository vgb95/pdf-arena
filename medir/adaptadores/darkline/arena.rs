// Darkline: adaptador de la arena. Protocolo: ver ../comun.h.
//
// Darkline (github.com/anomalyco/darkline, MIT o Apache-2.0) es un lector en Rust; su motor, sin
// interfaz, es el crate `reader-core`: hayro (de Linebender) con parches propios, que dibuja en CPU
// con vello_cpu. `arena.py compilar` copia este fichero como ejemplo de `reader-core` en una copia
// del repositorio fijada en un commit, y lo compila allí con su Cargo.lock y sus parches.
//
// Cada página se dibuja entera con `Document::render`, como hace la orden `darkline render` de su
// CLI con una sola página: con los hilos del rasterizador (los núcleos, 8 como mucho) y las
// anotaciones. Si el dibujo para en el presupuesto de seguridad del motor (`truncated`), la página
// sale como la deja el motor y se avisa por la salida de errores.
use reader_core::{CancelToken, Document, RenderRequest};
use std::io::Write;
use std::time::Instant;

fn json_str(s: &str) -> String {
    let mut o = String::from("\"");
    for c in s.chars() {
        match c {
            '"' => o.push_str("\\\""),
            '\\' => o.push_str("\\\\"),
            c if (c as u32) < 0x20 => o.push_str(&format!("\\u{:04x}", c as u32)),
            c => o.push(c),
        }
    }
    o.push('"');
    o
}

fn emitir(linea: String) {
    let mut out = std::io::stdout().lock();
    let _ = writeln!(out, "{linea}");
    let _ = out.flush();
}

fn error(paso: &str, n: usize, msg: &str) {
    let num = if n > 0 { format!(",\"n\":{n}") } else { String::new() };
    emitir(format!("{{\"paso\":\"{paso}\"{num},\"error\":{}}}", json_str(msg)));
}

fn guardar(prefijo: &str, n: usize, w: u32, h: u32, rgba: &[u8]) -> std::io::Result<()> {
    let mut f = std::io::BufWriter::new(std::fs::File::create(format!("{prefijo}_p{n}.ppm"))?);
    write!(f, "P6\n{w} {h}\n255\n")?;
    let mut fila = Vec::with_capacity(w as usize * 3);
    for y in 0..h as usize {
        fila.clear();
        for px in rgba[y * w as usize * 4..(y + 1) * w as usize * 4].chunks_exact(4) {
            fila.extend_from_slice(&px[..3]);
        }
        f.write_all(&fila)?;
    }
    f.flush()
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    if args.len() < 5 {
        eprintln!("uso: {} FICHERO LADO_PX PREFIJO PAGINA [PAGINA...]", args[0]);
        std::process::exit(2);
    }
    let (ruta, prefijo) = (&args[1], &args[3]);
    let lado: u32 = match args[2].parse() {
        Ok(l) if l > 0 && l <= 16384 => l,
        _ => {
            eprintln!("darkline: el lado debe estar entre 1 y 16384");
            std::process::exit(2);
        }
    };
    let version = option_env!("DARKLINE_COMMIT").unwrap_or("desconocida");
    emitir(format!("{{\"paso\":\"motor\",\"nombre\":\"Darkline\",\"version\":{}}}", json_str(version)));

    let t = Instant::now();
    let doc = match Document::open(ruta) {
        Ok(d) => d,
        Err(e) => {
            error("abrir", 0, &e.to_string());
            std::process::exit(1);
        }
    };
    let paginas = doc.page_count();
    emitir(format!("{{\"paso\":\"abrir\",\"s\":{:.6},\"paginas\":{paginas}}}", t.elapsed().as_secs_f64()));

    let hilos = std::thread::available_parallelism().map(|n| n.get().min(8) as u16).unwrap_or(4);
    let mut errores = 0;
    for a in &args[4..] {
        let n: usize = a.parse().unwrap_or(0);
        if n < 1 || n > paginas {
            error("pagina", n, "la página no existe");
            errores += 1;
            continue;
        }
        let t = Instant::now();
        let tam = match doc.page_size(n - 1) {
            Ok(s) => s,
            Err(e) => {
                error("pagina", n, &e.to_string());
                errores += 1;
                continue;
            }
        };
        // El motor redondea hacia arriba el tamaño en píxeles (ceil de puntos × escala, en f32): con la
        // escala exacta, una página de 14400 pt sale de 1001 px. Una milésima de píxel menos la deja en
        // `lado`, como en los demás lectores.
        let escala = ((lado as f64 - 1e-3) / f64::from(tam.w.max(tam.h).max(f32::MIN_POSITIVE))) as f32;
        let req = RenderRequest::page(n - 1, escala).threads(hilos);
        let bm = match doc.render(&req, &CancelToken::new()) {
            Ok(b) => b,
            Err(e) => {
                error("pagina", n, &e.to_string());
                errores += 1;
                continue;
            }
        };
        let s = t.elapsed().as_secs_f64();
        if bm.truncated {
            eprintln!("darkline: página {n}: el motor dejó de dibujar en su presupuesto de seguridad (truncated)");
        }
        if let Err(e) = guardar(prefijo, n, bm.width, bm.height, &bm.data) {
            error("pagina", n, &format!("no se pudo escribir el PPM: {e}"));
            errores += 1;
            continue;
        }
        emitir(format!(
            "{{\"paso\":\"pagina\",\"n\":{n},\"s\":{s:.6},\"pt\":[{:.3},{:.3}],\"px\":[{},{}]}}",
            tam.w, tam.h, bm.width, bm.height
        ));
    }
    std::process::exit(if errores != 0 { 1 } else { 0 });
}
