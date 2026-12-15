// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2025-2026 jjh138792
// MirageForge: https://github.com/jjh138792/MirageForge

import fs from 'node:fs';
import path from 'node:path';
import vm from 'node:vm';
import { fileURLToPath } from 'node:url';

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const WEBUI_ROOT = path.resolve(__dirname, '..');
const SRC_DIR = path.join(WEBUI_ROOT, 'src');
const I18N_DIR = path.join(SRC_DIR, 'i18n');
const I18N_MODULES_DIR = path.join(I18N_DIR, 'modules');

const REQUIRED_LOCALES = ['zh-CN', 'zh-TW', 'en-US'];
const CJK_RE = /[\u3400-\u9FFF\uF900-\uFAFF]/;
const SOURCE_EXTS = new Set(['.ts', '.tsx', '.js', '.jsx', '.vue']);

const REGEX_PREFIX_KEYWORDS = new Set([
  'return',
  'case',
  'throw',
  'in',
  'instanceof',
  'of',
  'typeof',
  'void',
  'delete',
  'new',
  'yield',
  'await',
  'else',
  'do',
]);

function walkFiles(dir, out = []) {
  if (!fs.existsSync(dir)) return out;
  for (const ent of fs.readdirSync(dir, { withFileTypes: true })) {
    const full = path.join(dir, ent.name);
    if (ent.isDirectory()) {
      walkFiles(full, out);
    } else if (SOURCE_EXTS.has(path.extname(ent.name))) {
      out.push(full);
    }
  }
  return out;
}

function preserveNewlines(text) {
  return text.replace(/[^\n]/g, ' ');
}

function isIdentStart(ch) {
  return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || ch === '_' || ch === '$';
}

function isIdentPart(ch) {
  return isIdentStart(ch) || (ch >= '0' && ch <= '9');
}

function tryScanRegexLiteral(code, startIdx) {
  let inCharClass = false;
  for (let j = startIdx + 1; j < code.length; j++) {
    const c = code[j];
    if (c === '\n' || c === '\r') return -1;
    if (c === '\\') {
      if (j + 1 >= code.length || code[j + 1] === '\n' || code[j + 1] === '\r') return -1;
      j++;
      continue;
    }
    if (c === '[') {
      inCharClass = true;
    } else if (c === ']' && inCharClass) {
      inCharClass = false;
    } else if (c === '/' && !inCharClass) {
      return j;
    }
  }
  return -1;
}

function stripJsComments(code) {
  let out = '';
  let state = 'NORMAL';
  let canStartRegex = true;
  // 记录模板字符串 `${ ... }` 嵌套的大括号深度
  const templateBraceStack = [];

  for (let i = 0; i < code.length; i++) {
    const ch = code[i];
    const next = code[i + 1] ?? '';

    if (state === 'NORMAL') {
      if (ch === '/' && next === '/') {
        state = 'LINE_COMMENT';
        out += '  ';
        i++;
        continue;
      }
      if (ch === '/' && next === '*') {
        state = 'BLOCK_COMMENT';
        out += '  ';
        i++;
        continue;
      }
      if (ch === '/' && canStartRegex) {
        const endIdx = tryScanRegexLiteral(code, i);
        if (endIdx > i) {
          let tail = endIdx;
          while (tail + 1 < code.length && /[a-zA-Z]/.test(code[tail + 1])) {
            tail++;
          }
          out += code.slice(i, tail + 1);
          i = tail;
          canStartRegex = false;
          continue;
        }
      }
      if (ch === "'") {
        state = 'SINGLE_QUOTE';
        out += ch;
        continue;
      }
      if (ch === '"') {
        state = 'DOUBLE_QUOTE';
        out += ch;
        continue;
      }
      if (ch === '`') {
        state = 'TEMPLATE';
        out += ch;
        continue;
      }

      if (ch === '{') {
        if (templateBraceStack.length > 0) {
          templateBraceStack[templateBraceStack.length - 1]++;
        }
        canStartRegex = true;
        out += ch;
        continue;
      }
      if (ch === '}') {
        if (templateBraceStack.length > 0) {
          if (templateBraceStack[templateBraceStack.length - 1] === 0) {
            templateBraceStack.pop();
            state = 'TEMPLATE';
            out += ch;
            continue;
          }
          templateBraceStack[templateBraceStack.length - 1]--;
        }
        canStartRegex = true;
        out += ch;
        continue;
      }

      if (isIdentStart(ch)) {
        let j = i;
        while (j + 1 < code.length && isIdentPart(code[j + 1])) j++;
        const word = code.slice(i, j + 1);
        out += word;
        canStartRegex = REGEX_PREFIX_KEYWORDS.has(word);
        i = j;
        continue;
      }

      if (ch >= '0' && ch <= '9') {
        out += ch;
        canStartRegex = false;
        continue;
      }

      if (ch === ')' || ch === ']') {
        out += ch;
        canStartRegex = false;
        continue;
      }

      if (!/\s/.test(ch)) {
        canStartRegex = true;
      }
      out += ch;
    } else if (state === 'LINE_COMMENT') {
      if (ch === '\n') {
        state = 'NORMAL';
        out += '\n';
      } else {
        out += ' ';
      }
    } else if (state === 'BLOCK_COMMENT') {
      if (ch === '*' && next === '/') {
        state = 'NORMAL';
        out += '  ';
        i++;
      } else {
        out += ch === '\n' ? '\n' : ' ';
      }
    } else if (state === 'SINGLE_QUOTE' || state === 'DOUBLE_QUOTE') {
      out += ch;
      if (ch === '\\' && i + 1 < code.length) {
        out += next;
        i++;
      } else if (
        ch === '\n' ||
        (state === 'SINGLE_QUOTE' && ch === "'") ||
        (state === 'DOUBLE_QUOTE' && ch === '"')
      ) {
        state = 'NORMAL';
        canStartRegex = false;
      }
    } else if (state === 'TEMPLATE') {
      if (ch === '\\' && i + 1 < code.length) {
        out += ch + next;
        i++;
      } else if (ch === '$' && next === '{') {
        out += '${';
        i++;
        templateBraceStack.push(0);
        state = 'NORMAL';
        canStartRegex = true;
      } else if (ch === '`') {
        out += ch;
        state = 'NORMAL';
        canStartRegex = false;
      } else {
        out += ch;
      }
    }
  }
  return out;
}

function stripCssComments(code) {
  return code.replace(/\/\*[\s\S]*?\*\//g, (m) => preserveNewlines(m));
}

function stripHtmlComments(code) {
  return code.replace(/<!--[\s\S]*?-->/g, (m) => preserveNewlines(m));
}

function stripCommentsForFile(filePath, raw) {
  if (!filePath.endsWith('.vue')) {
    return stripJsComments(raw);
  }
  // 分别剥离 <script>、<style> 和模板注释，同时严格保留原始行号
  let processed = raw.replace(
    /(<script\b[^>]*>)([\s\S]*?)(<\/script>)/gi,
    (_, open, body, close) => `${open}${stripJsComments(body)}${close}`
  );
  processed = processed.replace(
    /(<style\b[^>]*>)([\s\S]*?)(<\/style>)/gi,
    (_, open, body, close) => `${open}${stripCssComments(body)}${close}`
  );
  return stripHtmlComments(processed);
}

function flattenLeaves(obj, prefix = '', out = new Map()) {
  if (!obj || typeof obj !== 'object' || Array.isArray(obj)) return out;
  for (const [k, v] of Object.entries(obj)) {
    const fullKey = prefix ? `${prefix}.${k}` : k;
    if (v && typeof v === 'object' && !Array.isArray(v)) {
      flattenLeaves(v, fullKey, out);
    } else {
      out.set(fullKey, v);
    }
  }
  return out;
}

function extractPlaceholders(str) {
  const set = new Set();
  const re = /\{(\w+)\}/g;
  let m;
  while ((m = re.exec(str)) !== null) {
    set.add(m[1]);
  }
  return Array.from(set).sort().join(',');
}

function parseLocaleModule(filePath) {
  const raw = fs.readFileSync(filePath, 'utf8');
  const m = raw.match(/export\s+const\s+\w+(?:\s*:\s*[^=]+)?\s*=\s*/);
  if (!m || m.index === undefined) {
    throw new Error(`No exported dictionary object found in ${path.relative(WEBUI_ROOT, filePath)}`);
  }
  let body = raw.slice(m.index + m[0].length).trim();
  body = body.replace(/\s+as\s+const\s*;?\s*$/, '').replace(/;\s*$/, '');
  return vm.runInNewContext(`(${body})`, Object.create(null), { filename: filePath });
}

function checkLocaleDictionaries() {
  const errors = [];
  if (!fs.existsSync(I18N_MODULES_DIR)) {
    errors.push(`Missing i18n modules directory: ${path.relative(WEBUI_ROOT, I18N_MODULES_DIR)}`);
    return { errors, keyCount: 0, moduleCount: 0 };
  }

  const modFiles = fs
    .readdirSync(I18N_MODULES_DIR)
    .filter((f) => f.endsWith('.ts'))
    .sort()
    .map((f) => path.join(I18N_MODULES_DIR, f));

  if (modFiles.length === 0) {
    errors.push('No dictionary modules found under src/i18n/modules/');
    return { errors, keyCount: 0, moduleCount: 0 };
  }

  const globalLeaves = new Map();
  for (const loc of REQUIRED_LOCALES) globalLeaves.set(loc, new Map());

  for (const file of modFiles) {
    const rel = path.relative(WEBUI_ROOT, file);
    let modObj;
    try {
      modObj = parseLocaleModule(file);
    } catch (e) {
      errors.push(`[${rel}] Failed to parse locale module: ${e.message}`);
      continue;
    }

    for (const loc of REQUIRED_LOCALES) {
      if (!modObj || typeof modObj[loc] !== 'object') {
        errors.push(`[${rel}] Missing locale root "${loc}"`);
      }
    }

    const perLoc = new Map();
    for (const loc of REQUIRED_LOCALES) {
      const leaves = flattenLeaves(modObj?.[loc] ?? {});
      perLoc.set(loc, leaves);
      for (const [k, v] of leaves.entries()) {
        if (typeof v !== 'string' || v.trim().length === 0) {
          errors.push(`[${rel}] (${loc}) Key "${k}" must be a non-empty string`);
        }
        const gMap = globalLeaves.get(loc);
        if (gMap.has(k)) {
          errors.push(`[${rel}] (${loc}) Duplicate key "${k}" collides with another i18n module`);
        } else {
          gMap.set(k, v);
        }
      }
    }

    const baseLoc = REQUIRED_LOCALES[0];
    const baseKeys = perLoc.get(baseLoc);
    for (const loc of REQUIRED_LOCALES.slice(1)) {
      const curKeys = perLoc.get(loc);
      for (const k of baseKeys.keys()) {
        if (!curKeys.has(k)) {
          errors.push(`[${rel}] Missing key in "${loc}": ${k}`);
        } else {
          const pBase = extractPlaceholders(String(baseKeys.get(k)));
          const pCur = extractPlaceholders(String(curKeys.get(k)));
          if (pBase !== pCur) {
            errors.push(`[${rel}] Placeholder mismatch on "${k}": ${baseLoc}={${pBase}} vs ${loc}={${pCur}}`);
          }
        }
      }
      for (const k of curKeys.keys()) {
        if (!baseKeys.has(k)) {
          errors.push(`[${rel}] Extra key in "${loc}" not in "${baseLoc}": ${k}`);
        }
      }
    }
  }

  return {
    errors,
    keyCount: globalLeaves.get(REQUIRED_LOCALES[0]).size,
    moduleCount: modFiles.length,
  };
}

function checkHardcodedCjk(targetArgs) {
  const violations = [];
  let files;

  if (targetArgs.length > 0) {
    files = targetArgs
      .map((arg) => path.resolve(WEBUI_ROOT, arg))
      .filter((p) => fs.existsSync(p) && fs.statSync(p).isFile());
  } else {
    files = walkFiles(SRC_DIR);
  }

  const checkedFiles = [];
  for (const file of files) {
    const resolved = path.resolve(file);
    if (resolved.startsWith(I18N_DIR + path.sep)) continue;
    checkedFiles.push(resolved);

    const raw = fs.readFileSync(resolved, 'utf8');
    const stripped = stripCommentsForFile(resolved, raw);
    const lines = stripped.split(/\r?\n/);
    const rawLines = raw.split(/\r?\n/);
    const rel = path.relative(WEBUI_ROOT, resolved);

    for (let idx = 0; idx < lines.length; idx++) {
      if (CJK_RE.test(lines[idx])) {
        const snippet = (rawLines[idx] ?? '').trim().slice(0, 120);
        violations.push(`${rel}:${idx + 1}: ${snippet}`);
      }
    }
  }

  return { violations, checkedCount: checkedFiles.length };
}

const cliArgs = process.argv.slice(2).filter((a) => !a.startsWith('--'));
const dictRes = checkLocaleDictionaries();
const cjkRes = checkHardcodedCjk(cliArgs);

if (dictRes.errors.length > 0) {
  console.error(`\n[FAIL] i18n dictionary validation failed (${dictRes.errors.length} error(s)):`);
  for (const err of dictRes.errors) console.error(`  - ${err}`);
}

if (cjkRes.violations.length > 0) {
  console.error(`\n[FAIL] Found ${cjkRes.violations.length} hardcoded non-comment CJK line(s):`);
  for (const v of cjkRes.violations) console.error(`  - ${v}`);
}

if (dictRes.errors.length > 0 || cjkRes.violations.length > 0) {
  process.exit(1);
}

const scopeLabel = cliArgs.length > 0 ? `${cjkRes.checkedCount} specified file(s)` : `all ${cjkRes.checkedCount} source file(s)`;
console.log(
  `[PASS] i18n check passed: ${dictRes.moduleCount} module(s), ${dictRes.keyCount} synced keys across [${REQUIRED_LOCALES.join(', ')}], 0 hardcoded CJK in ${scopeLabel}.`
);
