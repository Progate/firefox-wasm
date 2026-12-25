// Writes `.interp` (a custom section, the wasm counterpart of ELF's PT_INTERP)
// into a program, like patchelf --set-interpreter. BrowserOS starts the
// interpreter instead of the program. The section goes after the custom
// sections at the head (`dylink.0`): the kernel reads only the head.
//
//   node set-interp.mjs <program> <interpreter path>
import {readFileSync, writeFileSync} from 'node:fs'

const [file, interpreter] = process.argv.slice(2)
if (!file || !interpreter) throw new Error('usage: set-interp.mjs <program> <interpreter path>')
const program = readFileSync(file)
if (program.readUInt32BE(0) !== 0x0061736d) throw new Error(`${file} is not a wasm module`)

const leb = (value) => {
  const bytes = []
  do {
    bytes.push((value & 0x7f) | (value > 0x7f ? 0x80 : 0))
    value >>>= 7
  } while (value)
  return bytes
}
const readLeb = (at) => {
  let value = 0
  for (let shift = 0; ; shift += 7) {
    const byte = program[at++]
    value += (byte & 0x7f) * 2 ** shift
    if (byte < 0x80) return [value, at]
  }
}

let at = 8
while (program[at] === 0) {
  const [size, start] = readLeb(at + 1)
  const [length, name] = readLeb(start)
  if (program.toString('utf8', name, name + length) === '.interp') throw new Error(`${file} already has .interp`)
  at = start + size
}
const name = Buffer.from('.interp')
const body = Buffer.concat([Buffer.from(leb(name.length)), name, Buffer.from(`${interpreter}\0`)])
writeFileSync(file, Buffer.concat([program.subarray(0, at), Buffer.from([0, ...leb(body.length)]), body, program.subarray(at)]))
