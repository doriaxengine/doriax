// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

// The Doriax editor speaks the Debug Adapter Protocol: this only tells
// VS Code where. The open editor, when it answers on its port, else
// "doriax-editor debug", which runs the project without one.
const vscode = require('vscode');
const net = require('net');

const DEFAULT_PORT = 3675;

function editorAnswers(port) {
    return new Promise((resolve) => {
        const socket = net.connect({ host: '127.0.0.1', port });
        const done = (answers) => {
            socket.destroy();
            resolve(answers);
        };
        socket.once('connect', () => done(true));
        socket.once('error', () => done(false));
        socket.setTimeout(500, () => done(false));
    });
}

class AdapterFactory {
    async createDebugAdapterDescriptor(session) {
        const config = session.configuration;
        const port = config.port || DEFAULT_PORT;
        if (config.request === 'attach' || await editorAnswers(port)) {
            return new vscode.DebugAdapterServer(port, '127.0.0.1');
        }
        const folder = session.workspaceFolder ? session.workspaceFolder.uri.fsPath : undefined;
        const project = config.project || folder;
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
    // F5 with no launch.json
    resolveDebugConfiguration(folder, config) {
        if (!config.type && !config.request) {
            config.type = 'doriax';
            config.request = 'launch';
            config.name = 'Debug Scene (Doriax)';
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
