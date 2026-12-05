import assert from "node:assert/strict";
import { readFile } from "node:fs/promises";
import path from "node:path";
import { pathToFileURL } from "node:url";

const [directory, expectedCommit] = process.argv.slice(2);
assert.ok(directory && expectedCommit, "Usage: verify_bundle.mjs <bundle-directory> <commit>");
const bundle = pathToFileURL(path.resolve(directory) + path.sep);
const root = new URL("../../../", import.meta.url);
const fixture = await readFile(new URL(
  "apps/BAAS/resource/auto_fight_workflow/tutorials/3. How To Release Ui Skill To Aru.json", root,
), "utf8");
const workflow = JSON.parse(fixture);
const { server_language_choice: profiles } = JSON.parse(await readFile(new URL("resource/static.json", root), "utf8"));
const manifest = JSON.parse(await readFile(new URL("contract-manifest.json", bundle), "utf8"));
const wasmBinary = await readFile(new URL("baas_afw.wasm", bundle));
const { default: createModule } = await import(new URL(manifest.glue_file ?? "baas_afw.js", bundle));

// Only the already-loaded module and the workflow text are available to the parser.
const requests = [];
globalThis.fetch = async (url) => {
  requests.push(String(url));
  throw new Error(`Unexpected fetch during offline validation: ${url}`);
};
const module = await createModule({ wasmBinary });
const encoder = new TextEncoder();
const decoder = new TextDecoder();
function invoke(request) {
  const bytes = encoder.encode(JSON.stringify(request));
  const input = module._malloc(bytes.length);
  const length = module._malloc(4);
  let output = 0;
  try {
    module.HEAPU8.set(bytes, input);
    output = module._baas_afw_invoke(input, bytes.length, length);
    assert.ok(output);
    const end = output + module.HEAPU32[length >>> 2];
    const response = JSON.parse(decoder.decode(module.HEAPU8.subarray(output, end)));
    assert.equal(response.ok, true, JSON.stringify(response));
    return response;
  } finally {
    if (output) module._baas_afw_free(output);
    module._free(length);
    module._free(input);
  }
}

const info = invoke({ op: "get_contract_info" });
assert.equal(info.protocol_version, 1);
assert.equal(info.protocol_version, manifest.protocol_version);
assert.equal(info.baas_cpp_commit, expectedCommit);
assert.equal(info.baas_cpp_commit, manifest.baas_cpp_commit);
assert.match(info.resource_identity, /^[0-9a-f]{64}$/);
assert.equal(info.resource_identity, manifest.resource_identity);
assert.deepEqual(info.server_languages, profiles);

const unknownSkill = structuredClone(workflow);
const skillIndex = unknownSkill.formation.all_appeared_skills.push("__missing_skill__") - 1;
const unknownFront = structuredClone(workflow);
unknownFront.formation.front[0] = "__missing_yolo_class__";
const unknownModel = structuredClone(workflow);
unknownModel.yolo_setting.model = "__missing_model__.onnx";

for (const [server, languages] of Object.entries(profiles)) {
  for (const language of languages) {
    const parse = (raw_json) => invoke({ op: "parse_workflow", server, language, raw_json });
    const valid = parse(fixture);
    assert.equal(valid.has_errors, false, JSON.stringify(valid.errors));
    for (const [document, expectedPath] of [
      [unknownSkill, `/formation/all_appeared_skills/${skillIndex}`],
      [unknownFront, "/formation/front/0"],
      [unknownModel, "/yolo_setting/model"],
    ]) {
      const result = parse(JSON.stringify(document));
      assert.equal(result.has_errors, true);
      assert.ok(result.errors.some(e => e.code === "RESOURCE_NOT_FOUND" && e.path === expectedPath),
        JSON.stringify(result.errors));
    }
    const malformed = parse("{");
    assert.equal(malformed.has_errors, true);
    assert.ok(malformed.errors.some(e => e.code === "JSON_PARSE_ERROR"));
    console.log(`Passed ${server}/${language}: tutorial, unknown skill, class and model, malformed JSON`);
  }
}
assert.deepEqual(requests, []);
