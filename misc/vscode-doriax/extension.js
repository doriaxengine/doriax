// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

// The Doriax editor speaks the Debug Adapter Protocol: this only tells
// VS Code where. The open editor, when it has the project, else
// "doriax-editor debug", which runs the project without one.
const vscode = require('vscode');
const net = require('net');
const fs = require('fs');
const path = require('path');

const DEFAULT_PORT = 3675;

function samePath(a, b) {
    const real = (p) => {
        try {
            return fs.realpathSync(p);
        } catch (e) {
            return path.resolve(p);
        }
    };
    const first = real(a);
    const second = real(b);
    return process.platform === 'win32' ? first.toLowerCase() === second.toLowerCase() : first === second;
}

// The project of the editor on the port, or null when none answers
function editorProject(port) {
    return new Promise((resolve) => {
        const socket = net.connect({ host: '127.0.0.1', port });
        let buffer = Buffer.alloc(0);
        const done = (project) => {
            socket.destroy();
            resolve(project);
        };
        socket.once('connect', () => {
            const body = JSON.stringify({ seq: 1, type: 'request', command: 'project' });
            socket.write('Content-Length: ' + Buffer.byteLength(body) + '\r\n\r\n' + body);
        });
        socket.on('data', (data) => {
            buffer = Buffer.concat([buffer, data]);
            const end = buffer.indexOf('\r\n\r\n');
            if (end < 0) return;
            const length = parseInt(/Content-Length:\s*(\d+)/i.exec(buffer.slice(0, end).toString())?.[1] || '-1', 10);
            if (length < 0 || buffer.length < end + 4 + length) return;
            try {
                const message = JSON.parse(buffer.slice(end + 4, end + 4 + length).toString());
                done(message.body && message.body.path ? message.body.path : null);
            } catch (e) {
                done(null);
            }
        });
        socket.once('error', () => done(null));
        socket.setTimeout(1000, () => done(null));
    });
}

class AdapterFactory {
    async createDebugAdapterDescriptor(session) {
        const config = session.configuration;
        const port = config.port || DEFAULT_PORT;
        const project = config.project || (session.workspaceFolder ? session.workspaceFolder.uri.fsPath : undefined);
        const open = await editorProject(port);
        if (config.request === 'attach' || (open && project && samePath(open, project))) {
            return new vscode.DebugAdapterServer(port, '127.0.0.1');
        }
        if (!project) {
            throw new Error('Doriax: open the project folder, or set "project" in the launch configuration');
        }
        const args = ['debug', '--project', project];
        if (config.trust) {
            args.push('--trust');
        }
        return new vscode.DebugAdapterExecutable(config.editorPath || 'doriax-editor', args);
    }
}

class ConfigurationProvider {
    // F5 with no launch.json; the adapter checks the project
    resolveDebugConfiguration(folder, config) {
        if (!config.type && !config.request) {
            config.type = 'doriax';
            config.request = 'launch';
            config.name = 'Debug Scene (Doriax)';
        }
        if (!config.project && folder) {
            config.project = folder.uri.fsPath;
        }
        return config;
    }
}

function activate(context) {
    context.subscriptions.push(vscode.debug.registerDebugAdapterDescriptorFactory('doriax', new AdapterFactory()));
    context.subscriptions.push(vscode.debug.registerDebugConfigurationProvider('doriax', new ConfigurationProvider()));
}

function deactivate() {}

module.exports = { activate, deactivate };
