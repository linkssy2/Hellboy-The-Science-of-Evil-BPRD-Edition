// Optional art build. Run with Node and sharp after editing the SVG.
// Both Windows projects embed the resulting cursor without a runtime dependency.
const fs = require('node:fs')
const path = require('node:path')
const sharp = require('sharp')
const art = path.resolve(__dirname, '../launcher/RightHand')
const sizes = [32, 40, 48, 56, 64, 80, 96, 128]

async function build() {
  const images = []
  const directory = Buffer.alloc(6 + 16 * sizes.length)
  directory.writeUInt16LE(2, 2) // Windows CUR
  directory.writeUInt16LE(sizes.length, 4)
  let offset = directory.length
  for (const size of sizes) {
    const pixels = await sharp(art + '.svg', { density: 576 }).resize(size).ensureAlpha().raw().toBuffer()
    const stride = Math.ceil(size / 32) * 4
    const mask = 40 + size * size * 4
    const image = Buffer.alloc(mask + size * stride)
    image.writeUInt32LE(40, 0) // BITMAPINFOHEADER
    image.writeUInt32LE(size, 4)
    image.writeUInt32LE(size * 2, 8)
    image.writeUInt16LE(1, 12)
    image.writeUInt16LE(32, 14)
    // Bottom-up BGRA and a DWORD-aligned 1-bit transparency mask.
    for (let y = 0; y < size; ++y) {
      for (let x = 0; x < size; ++x) {
        const src = ((size - y - 1) * size + x) * 4
        const dst = 40 + (y * size + x) * 4
        image[dst] = pixels[src + 2]
        image[dst + 1] = pixels[src + 1]
        image[dst + 2] = pixels[src]
        image[dst + 3] = pixels[src + 3]
        if (!pixels[src + 3]) image[mask + y * stride + (x >> 3)] |= 128 >> (x & 7)
      }
    }
    const entry = 6 + images.length * 16
    directory[entry] = directory[entry + 1] = size
    directory.writeUInt16LE(Math.floor(size * 7 / 128), entry + 4)
    directory.writeUInt16LE(Math.floor(size * 9 / 128), entry + 6)
    directory.writeUInt32LE(image.length, entry + 8)
    directory.writeUInt32LE(offset, entry + 12)
    images.push(image)
    offset += image.length
  }
  fs.writeFileSync(art + '.cur', Buffer.concat([directory, ...images]))
}
build().catch(error => { console.error(error); process.exitCode = 1 })
