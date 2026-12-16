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

function projectFolder(project) {
    return path.basename(project) === 'project.yaml' ? path.dirname(project) : project;
}

function samePath(a, b) {
    const real = (p) => {
        try {
            return fs.realpathSync(projectFolder(p));
        } catch (e) {
            return path.resolve(projectFolder(p));
        }
    };
    const first = real(a);
    const second = real(b);
    return process.platform === 'win32' ? first.toLowerCase() === second.toLowerCase() : first === second;
}

// What answers on the port: no editor, one busy with another IDE, or the project it has open
function editorProject(port) {
    return new Promise((resolve) => {
        const socket = net.connect({ host: '127.0.0.1', port });
        let buffer = Buffer.alloc(0);
        let connected = false;
        let settled = false;
        const done = (state, project) => {
            if (settled) return;
            settled = true;
            socket.destroy();
            resolve({ state, project });
        };
        socket.once('connect', () => {
            connected = true;
            const body = JSON.stringify({ seq: 1, type: 'request', command: 'project' });
            socket.write('Content-Length: ' + Buffer.byteLength(body) + '\r\n\r\n' + body);
        });
        socket.on('data', (data) => {
            buffer = Buffer.concat([buffer, data]);
            const end = buffer.indexOf('\r\n\r\n');
            if (end < 0) return;
            const header = /Content-Length:\s*(\d+)/i.exec(buffer.slice(0, end).toString());
            const length = header ? parseInt(header[1], 10) : -1;
            if (length < 0 || buffer.length < end + 4 + length) return;
            try {
                const message = JSON.parse(buffer.slice(end + 4, end + 4 + length).toString());
                done(message.body && message.body.path ? 'open' : 'none', message.body ? message.body.path : undefined);
            } catch (e) {
                done('none');
            }
        });
        // an editor that already has an IDE closes the next one
        socket.once('close', () => done(connected ? 'busy' : 'none'));
        socket.once('error', () => done(connected ? 'busy' : 'none'));
        socket.setTimeout(1000, () => done(connected ? 'busy' : 'none'));
    });
}

class AdapterFactory {
    async createDebugAdapterDescriptor(session) {
        const config = session.configuration;
        const port = config.port || DEFAULT_PORT;
        if (config.request === 'attach') {
            return new vscode.DebugAdapterServer(port, '127.0.0.1');
        }
        const project = config.project;
        const editor = await editorProject(port);
        if (editor.state === 'open' && project && samePath(editor.project, project)) {
            return new vscode.DebugAdapterServer(port, '127.0.0.1');
        }
        if (editor.state === 'busy') {
            throw new Error('Doriax: the editor on port ' + port + ' debugs with another IDE; end that session first');
        }
        if (!project) {
            throw new Error('Doriax: open the project folder, or set "project" in the launch configuration');
        }
        const args = ['debug', '--project', projectFolder(project)];
        if (config.trust) {
            args.push('--trust');
        }
        return new vscode.DebugAdapterExecutable(config.editorPath || 'doriax-editor', args);
    }
}

class ConfigurationProvider {
    // F5 with no launch.json
    resolveDebugConfiguration(folder, config) {
        if (!config.type && !config.request) {
            config.type = 'doriax';
            config.request = 'launch';
            config.name = 'Debug Scene (Doriax)';
        }
        return config;
    }

    // the adapter checks the project, as a whole path
    resolveDebugConfigurationWithSubstitutedVariables(folder, config) {
        if (!config.project && folder) {
            config.project = folder.uri.fsPath;
        } else if (config.project && folder && !path.isAbsolute(config.project)) {
            config.project = path.resolve(folder.uri.fsPath, config.project);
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
