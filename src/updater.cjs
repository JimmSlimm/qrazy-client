const physicalFiles = require('node:fs');
const crypto = require('node:crypto');
async function hashFile(file) {
  const digest = crypto.createHash('sha256');
  for await (const chunk of physicalFiles.createReadStream(file)) digest.update(chunk);
  return digest.digest('hex');
}
async function readBounded(response, limit, progress = () => {}) {
  if (!response.ok) { const error = new Error(`Update server returned HTTP ${response.status}`); error.status = response.status; throw error; }
  const reader = response.body.getReader(); const chunks = []; let size = 0;
  try {
    while (true) {
      const { done, value } = await reader.read(); if (done) break;
      size += value.byteLength; if (size > limit) throw new Error('Update download exceeded its declared size');
      chunks.push(Buffer.from(value)); progress(size);
    }
  } finally { await reader.cancel().catch(() => {}); }
  return Buffer.concat(chunks);
}
module.exports = {hashFile, readBounded};
