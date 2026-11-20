/* -*- js-indent-level: 8 -*- */
/*
 * Copyright the Collabora Office contributors.
 *
 * SPDX-License-Identifier: MPL-2.0
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

describe('Socket when the document gets a shared Python session', function () {
	let savedEnabled: boolean;
	let savedMap: any;
	let menubarRefreshes: number;
	let notebookbarRefreshes: number;
	let socket: any;

	beforeEach(function () {
		savedEnabled = window.enablePythonSession;
		savedMap = app.map;
		window.enablePythonSession = false;

		menubarRefreshes = 0;
		notebookbarRefreshes = 0;
		const map: any = {
			// The debug tools, switched off. The layouting service of the page can
			// still run its frame hooks while a test runs.
			_debug: {
				debugOn: false,
				enterRAF: () => undefined,
				exitRAF: () => undefined,
			},
			menubar: {
				refresh: () => {
					++menubarRefreshes;
				},
			},
			uiManager: {
				// The notebookbar itself has no refresh(), only its implementation has.
				notebookbar: {},
				refreshNotebookbarLayouts: () => {
					++notebookbarRefreshes;
				},
			},
		};
		app.map = map;
		socket = new Socket(map);
	});

	afterEach(function () {
		window.enablePythonSession = savedEnabled;
		app.map = savedMap;
	});

	it('shows Reset Python Session in the menubar and the notebookbar, once', function () {
		socket._onMessage({ textMsg: 'pythonsessionactive:' });
		nodeassert.strictEqual(window.enablePythonSession, true);
		nodeassert.strictEqual(menubarRefreshes, 1);
		nodeassert.strictEqual(notebookbarRefreshes, 1);

		socket._onMessage({ textMsg: 'pythonsessionactive:' });
		nodeassert.strictEqual(menubarRefreshes, 1);
		nodeassert.strictEqual(notebookbarRefreshes, 1);
	});

	it('manages without a menubar, and before there is a user interface', function () {
		delete (app.map as any).menubar;
		delete (app.map as any).uiManager;
		socket._onMessage({ textMsg: 'pythonsessionactive:' });
		nodeassert.strictEqual(window.enablePythonSession, true);
	});
});
