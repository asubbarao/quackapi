// The JavaScript half of test_arrow.py: node arrow_client.mjs URL DIRECTORY_WITH_NODE_MODULES
import assert from "node:assert/strict";
import { createRequire } from "node:module";
import { resolve } from "node:path";

const [url, modules] = process.argv.slice(2);
const arrow = createRequire(resolve(modules, "package.json"))("apache-arrow");
const { RecordBatchReader, tableFromArrays, tableFromIPC, tableToIPC } = arrow;
const type = "application/vnd.apache.arrow.stream";

// Collected, by asking for it.
const table = await tableFromIPC(fetch(`${url}/rows?n=1000`, { headers: { Accept: type } }));
assert.equal(table.numRows, 1000);
assert.deepEqual(table.get(999).toJSON(), { i: 999n, name: "name 999" });

// Streamed: batches are there before the answer has ended.
const response = await fetch(`${url}/big?n=500000`);
let rows = 0;
let batches = 0;
for await (const batch of await RecordBatchReader.from(response)) {
  rows += batch.numRows;
  batches += 1;
}
assert.equal(rows, 500000);
assert.ok(batches > 1);

const types = (await tableFromIPC(fetch(`${url}/types`))).get(0).toJSON();
assert.equal(types.text, "żółw 🦆");
assert.equal(types.feeling, "happy");

// Sent. JavaScript strings are dictionaries by default.
const made = tableFromArrays({ i: BigInt64Array.from([1n, 2n, 3n]), name: ["x", "y", "x"] });
const answer = await fetch(`${url}/load-big`, {
  method: "POST",
  headers: { "Content-Type": type },
  body: tableToIPC(made, "stream"),
});
assert.equal(answer.status, 200, await answer.clone().text());
assert.deepEqual(await answer.json(), [{ n: 3, total: 6, names: 2 }]);
