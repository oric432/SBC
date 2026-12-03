import path from "path";
import { defineConfig } from "vite";
import react from "@vitejs/plugin-react";

export default defineConfig({
    plugins: [react()],
    resolve: {
        alias: {
            "@": path.resolve(__dirname, "./src"),
        },
    },
    server: {
        port: 5173,
        proxy: {
            "/api/b2bua/routes/simulate": {
                target: `http://127.0.0.1:${process.env.SBC_SIMULATOR_PORT || "3002"}`,
            },
            "/api": {
                target: "http://localhost:3001",
            },
        },
    },
});
