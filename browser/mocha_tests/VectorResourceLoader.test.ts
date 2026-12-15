/* -*- js-indent-level: 8; fill-column: 100 -*- */
/*
 * Copyright the Collabora Office contributors.
 *
 * SPDX-License-Identifier: MPL-2.0
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

describe('VectorResourceLoader', function () {
	// The first bytes of every PNG file.
	const pngSignature = [0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a];

	// Reads a blob into a data: URL some time later, as FileReader does in the browser.
	class FileReaderStandIn {
		result: string | null = null;
		onload: (() => void) | null = null;
		onerror: (() => void) | null = null;

		readAsDataURL(blob: Blob): void {
			blob.arrayBuffer().then((buffer) => {
				let binary = '';
				for (const byte of Array.from(new Uint8Array(buffer)))
					binary += String.fromCharCode(byte);
				this.result = 'data:' + blob.type + ';base64,' + btoa(binary);
				if (this.onload) this.onload();
			});
		}
	}

	// Loads an image some time later, as the browser does under the Content-Security-Policy
	// of the editor page: an image comes only from a data: URL, and only PNG data decodes.
	class ImageStandIn {
		onload: (() => void) | null = null;
		onerror: (() => void) | null = null;
		complete = false;
		private _src = '';

		get src(): string {
			return this._src;
		}

		set src(url: string) {
			this._src = url;
			const decodes = /^data:image\/png;base64,iVBORw0KGgo/.test(url);
			Promise.resolve().then(() => {
				this.complete = true;
				if (decodes) {
					if (this.onload) this.onload();
				} else if (this.onerror) this.onerror();
			});
		}
	}

	let savedFileReader: any;
	let savedImage: any;
	beforeEach(function () {
		savedFileReader = (globalThis as any).FileReader;
		savedImage = (globalThis as any).Image;
		(globalThis as any).FileReader = FileReaderStandIn;
		(globalThis as any).Image = ImageStandIn;
	});
	afterEach(function () {
		(globalThis as any).FileReader = savedFileReader;
		(globalThis as any).Image = savedImage;
	});

	// A loader whose page S0 shows the image with checksum 7. The promise settles once an
	// image has decoded or turned out to be unavailable, on the settleOnCall-th such answer,
	// and holds the owners told of the load.
	function loaderWithImage(settleOnCall = 1): {
		loader: VectorResourceLoader;
		settled: Promise<Set<string>[]>;
	} {
		const told: Set<string>[] = [];
		let settle: (told: Set<string>[]) => void = () => {};
		const settled = new Promise<Set<string>[]>((resolve) => {
			settle = resolve;
		});
		let settledAnswers = 0;
		const loader = new VectorResourceLoader(
			(owners) => {
				if (owners) told.push(owners);
			},
			() => {
				if (++settledAnswers === settleOnCall) settle(told);
			},
		);
		SocketRecorder.during(() =>
			loader.add('S0', (walker) =>
				walker.walkPrimitives([
					{ type: 'bitmap', checksum: 7, matrix: [10, 0, 0, 10, 0, 0] } as any,
				]),
			),
		);
		return { loader: loader, settled: settled };
	}

	it('shows an image the engine sends as the bytes of its file', function () {
		const { loader, settled } = loaderWithImage();
		const bytes = new Uint8Array(pngSignature.concat([0, 0, 0, 13]));

		loader.handleImage({ checksum: 7, mime: 'image/png', bytes: bytes } as any);

		return settled.then((told) => {
			const image = loader.image(7);
			nodeassert.ok(image, 'the image is held once its bytes decode');
			nodeassert.strictEqual(
				image.src,
				'data:image/png;base64,' +
					btoa(String.fromCharCode(...Array.from(bytes))),
			);
			nodeassert.deepStrictEqual(
				told.map((owners) => Array.from(owners)),
				[['S0']],
				'the page that shows the image draws again',
			);
		});
	});

	it('gives up an image whose bytes do not decode, and does not ask for it again', function () {
		const { loader, settled } = loaderWithImage();

		loader.handleImage({
			checksum: 7,
			mime: 'image/png',
			bytes: new Uint8Array([1, 2, 3]),
		} as any);

		return settled.then((told) => {
			nodeassert.deepStrictEqual(told, [], 'no page is told of a load');
			const sent = SocketRecorder.during(() =>
				nodeassert.strictEqual(loader.image(7), undefined),
			);
			nodeassert.deepStrictEqual(sent, []);
		});
	});

	// The walk of content that shows the image with the checksum.
	function showing(
		checksum: number,
	): (walker: cool.VectorResourceWalker) => void {
		return (walker) =>
			walker.walkPrimitives([
				{
					type: 'bitmap',
					checksum: checksum,
					matrix: [10, 0, 0, 10, 0, 0],
				} as any,
			]);
	}

	// The request the loader sends for the image with the checksum.
	function requestFor(checksum: number): string {
		return (
			'commandvalues command=.uno:VectorRenderingGraphics?checksum=' + checksum
		);
	}

	// Re-asking for let-go images
	it('asks again for a let-go image once newer content of the same owner names it', function () {
		// S0 shows image 7, which the engine has let go of when the request comes.
		const { loader } = loaderWithImage();
		loader.handleImage({ checksum: 7, error: 'notfound' } as any);

		// S0 then shows image 8 instead, as when the cell changed in the meantime, so S0 no
		// longer uses 7.
		nodeassert.deepStrictEqual(
			SocketRecorder.during(() => loader.replace('S0', showing(8))),
			[requestFor(8)],
		);
		// Answers the request, so no request is left waiting for its timeout.
		loader.handleImage({ checksum: 8, error: 'notfound' } as any);

		// Content that names image 7 again comes from an engine that holds it again, as
		// after an undo, so it is asked for again.
		nodeassert.deepStrictEqual(
			SocketRecorder.during(() => loader.replace('S0', showing(7))),
			[requestFor(7)],
		);
		// Answers the request, so no request is left waiting for its timeout.
		loader.handleImage({ checksum: 7, error: 'notfound' } as any);
	});

	it('asks again for a let-go image whose later answer decoded, once it is dropped', function () {
		// S0 shows image 7. The promise settles the second time an answer for 7 settles, which
		// is when its bytes have decoded; the notfound answer settles first.
		const { loader, settled } = loaderWithImage(2);

		// Two answers for 7 come, as to a request sent again after the first one timed out:
		// the engine let go of 7 when the first request came, and holds it again when the
		// second comes, so that answer carries its bytes.
		loader.handleImage({ checksum: 7, error: 'notfound' } as any);
		loader.handleImage({
			checksum: 7,
			mime: 'image/png',
			bytes: new Uint8Array(pngSignature.concat([0, 0, 0, 13])),
		} as any);

		return settled.then(() => {
			nodeassert.ok(loader.image(7), 'the image is held once its bytes decode');

			// The decoded images are dropped, as when graphics memory is reclaimed. S0 still
			// shows 7, and the engine holds it, so a draw asks for it again.
			loader.dropImages();
			nodeassert.deepStrictEqual(
				SocketRecorder.during(() =>
					nodeassert.strictEqual(loader.image(7), undefined),
				),
				[requestFor(7)],
			);
			// Answers the request, so no request is left waiting for its timeout.
			loader.handleImage({ checksum: 7, error: 'notfound' } as any);
		});
	});

	// Error cases: unrecoverable image failures
	it(
		'does not ask again for an image whose bytes do not decode once content names it ' +
			'again',
		function () {
			// Passes without the re-ask too; guards that only an image the engine let go of is
			// asked for again.
			// S0 shows image 7, whose bytes do not decode.
			const { loader, settled } = loaderWithImage();
			loader.handleImage({
				checksum: 7,
				mime: 'image/png',
				bytes: new Uint8Array([1, 2, 3]),
			} as any);

			// Newer content of S0 that names 7 does not ask for it, as the engine would send
			// the same bytes.
			return settled.then(() => {
				nodeassert.deepStrictEqual(
					SocketRecorder.during(() => loader.replace('S0', showing(7))),
					[],
				);
			});
		},
	);

	it(
		'does not ask again for a font the engine does not hold when content names it ' +
			'again',
		function () {
			// Passes without asking again too; guards that only images are asked for again, as
			// the engine holds a font until the document closes.
			const loader = new VectorResourceLoader(() => {});
			const naming = (walker: cool.VectorResourceWalker) =>
				walker.walkPrimitives([
					{ type: 'textSimplePortion', fontId: 'f1' } as any,
				]);
			nodeassert.deepStrictEqual(
				SocketRecorder.during(() => loader.add('S0', naming)),
				['commandvalues command=.uno:VectorRenderingFont?id=f1'],
			);
			loader.handleFont({ fontId: 'f1' } as any);

			nodeassert.deepStrictEqual(
				SocketRecorder.during(() => loader.replace('S0', () => {})),
				[],
			);
			nodeassert.deepStrictEqual(
				SocketRecorder.during(() => loader.replace('S0', naming)),
				[],
			);
		},
	);
});
