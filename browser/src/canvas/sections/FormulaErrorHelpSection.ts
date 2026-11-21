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

interface FormulaErrorInfo {
	error: string; // e.g. "#DIV/0!"
	errorCode: number; // e.g. 532
	errorDescription: string; // e.g. "Error: Division by zero"
	details?: string; // the details of a failed add-in call, such as a traceback
}

class FormulaErrorHelpSection extends HTMLObjectSection {
	static sectionName = 'formula error help button';
	private errorInfo: FormulaErrorInfo;
	private menuDiv: HTMLDivElement | null = null;

	constructor(documentPosition: cool.SimplePoint, errorInfo: FormulaErrorInfo) {
		super(
			app.CSections.FormulaErrorHelpButton.name,
			null as unknown as number,
			null as unknown as number,
			documentPosition,
			'formula-error-help-btn',
			true,
		);

		this.errorInfo = errorInfo;

		const objectDiv = this.getHTMLObject();
		objectDiv.style.pointerEvents = '';

		const icon = document.createElement('div');
		icon.className = 'formula-error-icon';
		icon.textContent = '!';
		objectDiv.appendChild(icon);

		objectDiv.onclick = (e: MouseEvent) => {
			e.stopPropagation();
			e.preventDefault();
			if (this.menuDiv) {
				this.closeMenu();
			} else {
				this.openMenu();
			}
		};
	}

	zIndex: number = app.CSections.FormulaErrorHelpButton.zIndex;

	private openMenu(): void {
		this.closeMenu();

		const menu = document.createElement('div');
		menu.className = 'formula-error-menu';
		// A click inside the menu, as on its scrollbar or at the end of a text
		// selection, keeps it open; its items close it themselves.
		menu.onclick = (e: MouseEvent) => e.stopPropagation();

		// Error description header
		const header = document.createElement('div');
		header.className = 'formula-error-menu-header';
		const errorLabel = document.createElement('span');
		errorLabel.className = 'formula-error-menu-error-code';
		errorLabel.textContent = this.errorInfo.error;
		header.appendChild(errorLabel);
		const desc = document.createElement('span');
		desc.className = 'formula-error-menu-description';
		desc.textContent =
			' ' + (this.errorInfo.errorDescription || this.errorInfo.error);
		header.appendChild(desc);
		menu.appendChild(header);

		if (this.errorInfo.details) {
			const details = document.createElement('pre');
			details.className = 'formula-error-menu-details';
			details.textContent = this.errorInfo.details;
			menu.appendChild(details);
		}

		const sep = document.createElement('div');
		sep.className = 'formula-error-menu-separator';
		menu.appendChild(sep);

		// Help on this error
		this.addMenuItem(menu, _('Help on this error'), () => {
			// the help site 404s on any locale that is not in this list
			// prettier-ignore
			const siteLocales = [
				'ar', 'ast', 'bg', 'ca', 'ca-valencia',
				'cs', 'da', 'de', 'el', 'en-GB', 'en-US',
				'eo', 'es', 'et', 'eu', 'fi', 'fr', 'gl',
				'he', 'hr', 'hu', 'id', 'is', 'it', 'ja',
				'ko', 'lo', 'lt', 'lv', 'nb', 'nl', 'nn',
				'pl', 'pt', 'pt-BR', 'ro', 'ru', 'sk', 'sl',
				'sq', 'sv', 'tr', 'uk', 'vi', 'zh-CN',
				'zh-TW',
			];

			const uiLocale = window.langParam || 'en-US';
			// the UI locale if the site has it, else its bare language, else English
			const candidates = [uiLocale, uiLocale.split('-')[0]];
			const locale = candidates.find((l) => siteLocales.includes(l)) ?? 'en-US';
			const url = `https://help.collaboraoffice.com/latest/${locale}/text/scalc/05/02140000.html?DbPAR=CALC`;
			window.open(url, '_blank', 'noopener');
		});

		// Inspect with Function Wizard
		this.addMenuItem(menu, _('Inspect with Function Wizard'), () => {
			app.map.sendUnoCommand('.uno:FunctionDialog');
		});

		// Edit in Formula Bar
		this.addMenuItem(menu, _('Edit in Formula Bar'), () => {
			app.map.sendUnoCommand('.uno:StartFormula');
			app.map.onFormulaBarFocus();
			app.map.formulabarFocus();
		});

		// AI help (conditional)
		if (app.LOUtil.isAIAssistantOn(app.map)) {
			this.addMenuItem(menu, _('Help fix this error with AI'), () => {
				app.dispatcher.dispatch('helpfixformulaerror');
			});
		}

		const objectDiv = this.getHTMLObject();
		objectDiv.appendChild(menu);
		this.menuDiv = menu;

		// A menu that does not fit below or right of the button opens above or
		// left of it when there is more room there, and is cut to the room on
		// that side, 8 px from the window edge, scrolling inside. The width is
		// fitted first, as a narrower menu wraps its text and grows taller.
		const button = objectDiv.getBoundingClientRect();
		const roomBelow = window.innerHeight - button.bottom;
		const roomRight = window.innerWidth - button.left;
		if (menu.getBoundingClientRect().right > window.innerWidth) {
			const left = button.right > roomRight;
			if (left) menu.classList.add('formula-error-menu-left');
			const room = left ? button.right : roomRight;
			menu.style.maxWidth = `${Math.max(0, room - 8)}px`;
			menu.style.minWidth = '0';
		}
		if (menu.getBoundingClientRect().bottom > window.innerHeight) {
			const above = button.top > roomBelow;
			if (above) menu.classList.add('formula-error-menu-above');
			const room = above ? button.top : roomBelow;
			menu.style.maxHeight = `${Math.max(0, room - 8)}px`;
		}

		// Close menu when clicking outside
		const closeHandler = (ev: MouseEvent) => {
			if (!objectDiv.contains(ev.target as Node)) {
				this.closeMenu();
				document.removeEventListener('mousedown', closeHandler);
			}
		};
		setTimeout(() => {
			document.addEventListener('mousedown', closeHandler);
		}, 0);
	}

	private addMenuItem(
		container: HTMLElement,
		label: string,
		action: () => void,
	): void {
		const item = document.createElement('div');
		item.className = 'formula-error-menu-item';
		item.textContent = label;
		item.onclick = (e: MouseEvent) => {
			e.stopPropagation();
			e.preventDefault();
			FormulaErrorHelpSection.hide();
			action();
		};
		container.appendChild(item);
	}

	private closeMenu(): void {
		if (this.menuDiv) {
			this.menuDiv.remove();
			this.menuDiv = null;
		}
	}

	// Whether this button is at documentPosition and shows errorInfo.
	private shows(
		documentPosition: cool.SimplePoint,
		errorInfo: FormulaErrorInfo,
	): boolean {
		return (
			this.position[0] === Math.round(documentPosition.pX) &&
			this.position[1] === Math.round(documentPosition.pY) &&
			this.errorInfo.error === errorInfo.error &&
			this.errorInfo.errorDescription === errorInfo.errorDescription &&
			this.errorInfo.details === errorInfo.details
		);
	}

	public static show(
		documentPosition: cool.SimplePoint,
		errorInfo: FormulaErrorInfo,
	): void {
		// The same error sent again for the cell, as a recalculation does,
		// keeps the shown button and a menu open on it.
		const shown = app.sectionContainer.getSectionWithName(
			app.CSections.FormulaErrorHelpButton.name,
		) as FormulaErrorHelpSection | null;
		if (shown && shown.shows(documentPosition, errorInfo)) return;
		FormulaErrorHelpSection.hide();
		const section = new FormulaErrorHelpSection(documentPosition, errorInfo);
		app.sectionContainer.addSection(section);
	}

	public static hide(): void {
		if (FormulaErrorHelpSection.isOpen())
			app.sectionContainer.removeSection(
				app.CSections.FormulaErrorHelpButton.name,
			);
	}

	public static isOpen(): boolean {
		return app.sectionContainer.doesSectionExist(
			app.CSections.FormulaErrorHelpButton.name,
		);
	}
}

app.definitions.formulaErrorHelpSection = FormulaErrorHelpSection;
