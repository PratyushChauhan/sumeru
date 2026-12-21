import path from "node:path";
import { fileURLToPath } from "node:url";
import tailwindcss from "@tailwindcss/vite";
import { defineConfig } from "vite";
import { svelte } from "@sveltejs/vite-plugin-svelte";

const root = path.dirname(fileURLToPath(import.meta.url));

export default defineConfig({
  plugins: [tailwindcss(), svelte()],
  clearScreen: false,
  resolve: {
    alias: {
      $lib: path.resolve(root, "src/lib"),
    },
  },
  server: {
    port: 1420,
    strictPort: true,
    // Prefer 127.0.0.1: WebKit "unable to connect to localhost" when ::1 differs.
    host: "127.0.0.1",
  },
  build: { target: "safari13" },
});
