import { defineConfig } from 'vite';
import { resolve, dirname } from 'path';
import { fileURLToPath } from 'url';
import { readFile } from 'fs/promises';
import { transform } from 'esbuild';

const __dirname = dirname(fileURLToPath(import.meta.url));

/**
 * Ship JIT minified, keep it readable in the repo.
 *
 * The vendored copy is the 2013 release as published: 18,540 lines, 530kB
 * raw and 108kB gzipped, loaded as a blocking script in the head. It is the
 * single largest thing on the critical path after the wallet.
 *
 * Minifying the vendored file in place would cost something real, though —
 * a dozen comments through MusicGraph.js cite JIT internals by line number
 * (jit.js:17887 for hyperbolic compactness, jit.js:2099 for the hit-test
 * loop), and those citations are how anyone finds their way around a
 * library that is no longer maintained. So the readable copy stays as the
 * reference and the dev server keeps serving it; only the build swaps in a
 * minified one.
 *
 * The MIT notice is re-attached by hand because esbuild does not recognise
 * a bare `Copyright` block as a legal comment, and dropping it would be a
 * licence violation.
 */
function minifyJit() {
    const vendored = resolve(__dirname, 'public/lib/jit.js');

    return {
        name: 'polaris:minify-jit',
        apply: 'build',

        async generateBundle() {
            const source = await readFile(vendored, 'utf8');
            const notice = source.slice(0, source.indexOf('*/') + 2);
            // No `target`: this is a minify, not a syntax transform. JIT is
            // ES3-era code with an `arguments.callee` recursion in it, and
            // anything that moved it to strict mode would break that.
            const { code } = await transform(source, { minify: true, legalComments: 'none' });

            this.emitFile({
                type: 'asset',
                fileName: 'lib/jit.min.js',
                source: `${notice}\n${code}`,
            });
        },

        transformIndexHtml: {
            order: 'post',
            handler: (html) => html.replace(/(\.\/|\/)lib\/jit\.js/g, '$1lib/jit.min.js'),
        },
    };
}

export default defineConfig({
    plugins: [minifyJit()],
    server: {
        port: 5173,
        proxy: {
            '/api': {
                target: 'http://localhost:3000',
                changeOrigin: true,
            },
        },
    },
    build: {
        outDir: 'dist',
        sourcemap: true,
        rollupOptions: {
            // Multi-page build. Without this, only index.html ships in
            // production and the second entry is dev-only — its inline
            // <script type="module"> would never get extracted into a
            // CSP-compatible external chunk.
            input: {
                main:   resolve(__dirname, 'index.html'),    // graph — the home page
                submit: resolve(__dirname, 'submit.html'),   // release submission form
            },
        },
    },
});
