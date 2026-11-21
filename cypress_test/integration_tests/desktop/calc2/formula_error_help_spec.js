/* -*- js-indent-level: 8 -*- */

/* global describe it cy require beforeEach expect */
var helper = require('../../common/helper');
var calcHelper = require('../../common/calc_helper');

describe(['tagdesktop'], 'Formula error help', function() {

	beforeEach(function() {
		helper.setupAndLoadDocument('calc/formulabar.ods', false, false, undefined, 'vector=false');
		helper.typeIntoInputField(helper.addressInputSelector, 'D2');
		calcHelper.typeIntoFormulabar('=1/0{enter}');
		helper.typeIntoInputField(helper.addressInputSelector, 'D2');
	});

	function assertMenuInsideWindow() {
		cy.getFrameWindow().then(function(win) {
			cy.cGet('.formula-error-menu').then(function(menu) {
				var rect = menu[0].getBoundingClientRect();
				expect(rect.left).to.be.at.least(0);
				expect(rect.top).to.be.at.least(0);
				expect(rect.right).to.be.at.most(win.innerWidth);
				expect(rect.bottom).to.be.at.most(win.innerHeight);
			});
		});
	}

	it('The error menu wraps, fits the window and stays open on a click inside it', function() {
		cy.cGet('.formula-error-help-btn').should('be.visible');
		cy.cGet('.formula-error-help-btn').click();
		cy.cGet('.formula-error-menu').should('be.visible');

		// A click inside the menu does not reach the button, which would close it.
		cy.cGet('.formula-error-menu-header').click();
		cy.cGet('.formula-error-menu').should('be.visible');

		cy.cGet('.formula-error-menu-description')
			.should('have.css', 'white-space', 'normal');

		assertMenuInsideWindow();
	});

	it('The error menu shows details, stays open on the same error and goes with the error', function() {
		var lines = [];
		for (var i = 1; i <= 60; i++)
			lines.push('  File "<cell>", line ' + i + ', in <module>');
		var state = {
			error: '#VALUE!',
			errorCode: 519,
			errorDescription: 'x'.repeat(512),
			details: lines.join('\n'),
		};

		// The state the cell's own error sends comes first, so it does not replace this one.
		cy.cGet('.formula-error-help-btn').should('be.visible');
		cy.getFrameWindow().then(function(win) {
			return helper.processToIdle(win);
		});
		cy.getFrameWindow().then(function(win) {
			win.app.map._docLayer._onCellFormulaError(state);
		});
		cy.cGet('.formula-error-help-btn').click();
		cy.cGet('.formula-error-menu').should('be.visible');
		cy.cGet('.formula-error-menu-description').should('contain.text', state.errorDescription);
		cy.cGet('.formula-error-menu-details').should('contain.text', lines[59]);
		assertMenuInsideWindow();

		cy.getFrameWindow().then(function(win) {
			win.app.map._docLayer._onCellFormulaError(state);
		});
		cy.cGet('.formula-error-menu').should('be.visible');

		cy.getFrameWindow().then(function(win) {
			win.app.map._docLayer._onCellFormulaError('');
		});
		cy.cGet('.formula-error-help-btn').should('not.exist');
	});
});
