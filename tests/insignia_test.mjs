/* v0.20.33: lo que hace web/insignia.html con cada archivo. Uso: node insignia_test.mjs carpeta (de insignia_datos.py) */
Object.defineProperty(globalThis, 'navigator', { value: { language: 'es' }, configurable: true }); // los mensajes, en español
import { readFileSync, openAsBlob } from 'node:fs';
const js = readFileSync(new URL('../web/insignia.html', import.meta.url), 'utf8').split('<script>')[1].split('/* ---- la página ---- */')[0]
  .replace("const $ = i => document.getElementById(i);", '');
const { eepromVersion, disco, cuentas, claves, lee } = new Function(js + '; return { eepromVersion, disco, cuentas, claves, lee };')();
const d = process.argv[2] + '/', igual = (a, b) => a.length === b.length && a.every((x, i) => x === b[i]);
let malas = 0;
const bien = (c, q) => { if (!c) { malas++; console.log('FALLA:', q); } };
const abre = async n => Object.assign(await openAsBlob(d + n), { name: n });

bien(eepromVersion(new Uint8Array(readFileSync(d + 'eeprom.bin'))) === '1.1 a 1.4', 'EEPROM');
bien(eepromVersion(new Uint8Array(readFileSync(d + 'eeprom_mala.bin'))) === null, 'EEPROM cambiada');
const cuenta = new Uint8Array(readFileSync(d + 'cuenta.bin'));
for (const n of ['disco.img', 'disco.qcow2', 'viejo.qcow2', 'comprimido.qcow2', 'chico.qcow2', 'chico_c.qcow2']) {
  const l = await disco(await abre(n)), b = await l(0x1000, 0x2000);
  bien(String.fromCharCode(...await l(0x600, 4)) === 'BRFR' && igual(b, cuenta) && cuentas(b) === 1, n);
  bien(igual(await l(0x7FF00, 0x400), new Uint8Array(readFileSync(d + 'disco.img').subarray(0x7FF00, 0x80300))), n + ': entre dos grupos');
}
bien(cuentas(await (await disco(await abre('sin_cuenta.img')))(0x1000, 0x2000)) === 0, 'sin cuenta');
for (const [n, dice] of [['encima.qcow2', 'depende de otro'], ['zstd.qcow2', 'qemu-img']]) {
  let x = ''; try { await (await disco(await abre(n)))(0x1000, 0x2000); } catch (e) { x = e.message; }
  bien(x.includes(dice), n + ': ' + x);
}
const c = await claves(await abre('halo2.ram'));
bien(igual(c.b, new Uint8Array(readFileSync(d + 'claves.bin'))), 'las claves');
bien(c.juegos.get(0x4D530064) === 'Halo 2' && c.juegos.size === 2, 'el juego: ' + [...c.juegos.values()]);
let x = ''; try { await claves(await abre('sin_juego.ram')); } catch (e) { x = e.message; }
bien(x.includes('ningún juego'), 'sin juego: ' + x);
bien(await claves(await abre('disco.img')) === null, 'un disco no es la memoria');
console.log(malas ? 'FALLÓ' : 'todo bien');
process.exit(malas ? 1 : 0);
