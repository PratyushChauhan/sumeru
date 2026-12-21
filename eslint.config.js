// Lints JS/Svelte for AGENTS.md safety rules; run via `npm run lint` (zero warnings).
import js from "@eslint/js";
import svelte from "eslint-plugin-svelte";
import globals from "globals";

export default [
  { ignores: ["dist/", "dist-macos/", "dist-linux/", "macos/", "docs/.vitepress/cache/", "docs/.vitepress/dist/"] },
  js.configs.recommended,
  ...svelte.configs.recommended,
  { languageOptions: { globals: globals.browser } },
  { files: ["packages/**", "scripts/**", "docs/**", "**/*.test.js", "*.config.js"], languageOptions: { globals: globals.node } },
  {
    rules: {
      "max-lines-per-function": ["error", { max: 60, skipBlankLines: true, skipComments: true }], // rule 4
      "no-empty": ["error", { allowEmptyCatch: false }], // rule 7
      "no-unused-vars": "error",
      "no-eval": "error", "no-implied-eval": "error", "no-new-func": "error", // rule 9
      "svelte/no-useless-mustaches": ["error", { ignoreStringEscape: true }], // {"a\nb"} needs the mustache
    },
  },
];
