/* -*- Mode: C++; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4; fill-column: 100 -*- */
/*
 * Copyright the Collabora Office contributors.
 *
 * SPDX-License-Identifier: MPL-2.0
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#include "addin.hxx"
#include "anyjson.hxx"
#include "bridge.hxx"

#include <com/sun/star/beans/XPropertySetInfo.hpp>
#include <com/sun/star/document/XDocumentProperties.hpp>
#include <com/sun/star/document/XDocumentPropertiesSupplier.hpp>
#include <com/sun/star/lang/IllegalArgumentException.hpp>
#include <org/collaboraoffice/sheet/AddInFunctionCapability.hpp>
#include <cpo/uno/XComponentContext.hpp>
#include <cpo/uno/XInterface.hpp>
#include <cppuhelper/supportsservice.hxx>
#include <sal/log.hxx>
#include <tools/debug.hxx>

using namespace css;
using namespace cpo;
using namespace co::pythoncompute;

constexpr OUString ADDIN_SERVICE = u"com.sun.star.sheet.AddIn"_ustr;
constexpr OUString MY_SERVICE = u"org.collaboraoffice.sheet.addin.PythonComputeFunctions"_ustr;
// User-defined document property opting the document into a shared session.
constexpr OUString SHARED_SESSION_PROPERTY = u"PythonSharedSession"_ustr;
/// User-defined document property: Python code the service runs before each =PY() cell.
constexpr OUString INIT_SCRIPT_PROPERTY = u"PythonInitScript"_ustr;

namespace
{
// Get the calling document's user-defined properties, or empty when xCaller supplies none.
uno::Reference<beans::XPropertySet>
documentUserProperties(const uno::Reference<beans::XPropertySet>& xCaller)
{
    const uno::Reference<document::XDocumentPropertiesSupplier> xSupplier(xCaller,
                                                                          uno::UNO_QUERY);
    if (!xSupplier.is())
        return {};
    const uno::Reference<document::XDocumentProperties> xProps
        = xSupplier->getDocumentProperties();
    if (!xProps.is())
        return {};
    return uno::Reference<beans::XPropertySet>(xProps->getUserDefinedProperties(),
                                               uno::UNO_QUERY);
}

// Get user-defined property rName from xUser, or void if absent.
uno::Any userProperty(const uno::Reference<beans::XPropertySet>& xUser, const OUString& rName)
{
    if (!xUser.is())
        return {};
    const uno::Reference<beans::XPropertySetInfo> xInfo = xUser->getPropertySetInfo();
    if (!xInfo.is() || !xInfo->hasPropertyByName(rName))
        return {};
    return xUser->getPropertyValue(rName);
}

// Test whether xUser has boolean PythonSharedSession set to true.
bool documentAsksSharedSession(const uno::Reference<beans::XPropertySet>& xUser)
{
    bool bShared = false;
    return (userProperty(xUser, SHARED_SESSION_PROPERTY) >>= bShared) && bShared;
}

/** The document's init script: its user-defined property PythonInitScript when that is a string,
    else empty (no script). */
OUString documentInitScript(const uno::Reference<beans::XPropertySet>& xUser)
{
    OUString aScript;
    userProperty(xUser, INIT_SCRIPT_PROPERTY) >>= aScript;
    return aScript;
}
} // namespace

extern "C" SAL_DLLPUBLIC_EXPORT cpo::uno::XInterface*
scaddins_CollaboraOfficePythonComputeAddIn_get_implementation(
    cpo::uno::XComponentContext*, cpo::uno::Sequence<cpo::uno::Any> const&)
{
    return cppu::acquire(new ScaPythonComputeAddIn());
}

ScaPythonComputeAddIn::ScaPythonComputeAddIn()
{
    m_aLocale.Language = u"en"_ustr;
    m_aLocale.Country = u"US"_ustr;
}

ScaPythonComputeAddIn::~ScaPythonComputeAddIn() = default;

cpo::uno::Any ScaPythonComputeAddIn::getPy(const css::table::CellAddress& rCallerCell,
                                           const uno::Reference<beans::XPropertySet>& xCaller,
                                           const OUString& aCode,
                                           const cpo::uno::Sequence<cpo::uno::Any>& aData)
{
    // Calc calls add-ins with SolarMutex held; the bridge state relies on it.
    DBG_TESTSOLARMUTEX();
    if (aCode.isEmpty())
        throw lang::IllegalArgumentException(u"PY() requires non-empty code"_ustr, getXWeak(), 2);
    SAL_INFO("scaddins.pythoncompute", "getPy cell=(" << rCallerCell.Sheet << ','
                                                      << rCallerCell.Column << ','
                                                      << rCallerCell.Row << ") codeLen="
                                                      << aCode.getLength()
                                                      << " dataArity=" << aData.getLength());
    // Exception boundary: the IllegalArgumentException above is the only one that reaches
    // Calc; anything from startCompute (bad_alloc, JSON writer) becomes #N/A for this call.
    rtl::Reference<PythonComputeVolatileResult> xVol;
    try
    {
        const uno::Reference<beans::XPropertySet> xUser = documentUserProperties(xCaller);
        // coolwsd enforces the session mode and creates the session. The document only requests it.
        const bool bShared
            = sessionConfig() == SessionConfig::Document && documentAsksSharedSession(xUser);
        xVol = startCompute(rCallerCell, aCode, aData, bShared, documentInitScript(xUser));
    }
    catch (...)
    {
        SAL_WARN("scaddins.pythoncompute", "getPy: exception -> #N/A");
        return makeFormulaErrorAny(FormulaError::NotAvailable);
    }
    // Prefer XVolatileResult (unambiguous); WeakImplHelper has multiple XInterface bases.
    cpo::uno::Any aRet;
    aRet <<= uno::Reference<sheet::XVolatileResult>(xVol);
    return aRet;
}

cpo::uno::Any ScaPythonComputeAddIn::getPython(const css::table::CellAddress& rCallerCell,
                                               const uno::Reference<beans::XPropertySet>& xCaller,
                                               const OUString& aCode,
                                               const cpo::uno::Sequence<cpo::uno::Any>& aData)
{
    return getPy(rCallerCell, xCaller, aCode, aData);
}

OUString ScaPythonComputeAddIn::getServiceName() { return MY_SERVICE; }

OUString ScaPythonComputeAddIn::getImplementationName()
{
    return u"org.collaboraoffice.sheet.addin.PythonComputeFunctionsImpl"_ustr;
}

bool ScaPythonComputeAddIn::supportsService(const OUString& aServiceName)
{
    return cppu::supportsService(this, aServiceName);
}

cpo::uno::Sequence<OUString> ScaPythonComputeAddIn::getSupportedServiceNames()
{
    return { ADDIN_SERVICE, MY_SERVICE };
}

void ScaPythonComputeAddIn::setLocale(const lang::Locale& eLocale) { m_aLocale = eLocale; }

lang::Locale ScaPythonComputeAddIn::getLocale() { return m_aLocale; }

OUString ScaPythonComputeAddIn::getProgrammaticFuntionName(const OUString& aDisplayName)
{
    const OUString s = aDisplayName.toAsciiUpperCase();
    if (s == "PY")
        return u"getPy"_ustr;
    if (s == "PYTHON")
        return u"getPython"_ustr;
    return {};
}

OUString ScaPythonComputeAddIn::getDisplayFunctionName(const OUString& aProgrammaticName)
{
    if (aProgrammaticName == "getPy")
        return u"PY"_ustr;
    if (aProgrammaticName == "getPython")
        return u"PYTHON"_ustr;
    return aProgrammaticName;
}

OUString ScaPythonComputeAddIn::getFunctionDescription(const OUString& aProgrammaticName)
{
    if (aProgrammaticName == "getPy" || aProgrammaticName == "getPython")
        return u"Executes Python via the remote compute service (interim #BUSY!). "
               "Assign output to result."_ustr;
    return {};
}

OUString ScaPythonComputeAddIn::getDisplayArgumentName(const OUString& aProgrammaticName,
                                                       sal_Int32 nArgument)
{
    if (aProgrammaticName != "getPy" && aProgrammaticName != "getPython")
        return {};
    // Arguments 0 and 1 are the hidden callerCell and caller, which Calc never shows.
    switch (nArgument)
    {
        case 2:
            return u"code"_ustr;
        case 3:
            return u"data"_ustr;
        default:
            return {};
    }
}

OUString ScaPythonComputeAddIn::getArgumentDescription(const OUString& aProgrammaticName,
                                                       sal_Int32 nArgument)
{
    if (aProgrammaticName != "getPy" && aProgrammaticName != "getPython")
        return {};
    switch (nArgument)
    {
        case 2:
            return u"Python source. Assign the return value to result."_ustr;
        case 3:
            return u"Optional cell range(s) injected as data."_ustr;
        default:
            return {};
    }
}

OUString ScaPythonComputeAddIn::getProgrammaticCategoryName(const OUString&)
{
    return u"Add-In"_ustr;
}

OUString ScaPythonComputeAddIn::getDisplayCategoryName(const OUString& aProgrammaticName)
{
    return getProgrammaticCategoryName(aProgrammaticName);
}

cpo::uno::Sequence<sheet::LocalizedName>
ScaPythonComputeAddIn::getCompatibilityNames(const OUString& aProgrammaticName)
{
    sheet::LocalizedName aName;
    aName.Locale = m_aLocale;
    if (aProgrammaticName == "getPy")
        aName.Name = u"PY"_ustr;
    else if (aProgrammaticName == "getPython")
        aName.Name = u"PYTHON"_ustr;
    else
        return {};
    return { aName };
}

sal_Int32 ScaPythonComputeAddIn::getFunctionCapabilities(const OUString& aProgrammaticName)
{
    // Error cells of a range or matrix argument reach Python as their error text.
    if (aProgrammaticName == "getPy" || aProgrammaticName == "getPython")
        return org::collaboraoffice::sheet::AddInFunctionCapability::ERRORS_AS_TEXT;
    return 0;
}

/* vim:set shiftwidth=4 softtabstop=4 expandtab: */
