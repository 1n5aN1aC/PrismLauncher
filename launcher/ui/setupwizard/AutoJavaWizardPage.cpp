#include "AutoJavaWizardPage.h"
#include "ui_AutoJavaWizardPage.h"

#include "Application.h"
#include "BuildConfig.h"
#include "settings/SettingsObject.h"

AutoJavaWizardPage::AutoJavaWizardPage(QWidget* parent) : BaseWizardPage(parent), ui(new Ui::AutoJavaWizardPage)
{
    ui->setupUi(this);
}

AutoJavaWizardPage::~AutoJavaWizardPage()
{
    delete ui;
}

bool AutoJavaWizardPage::isRequired()
{
    auto* settings = APPLICATION->settings();
    return BuildConfig.JAVA_DOWNLOADER_ENABLED && !settings->get("AutomaticJavaDownload").toBool() &&
           !settings->get("UserAskedAboutAutomaticJavaDownload").toBool() && !settings->get("IgnoreJavaWizard").toBool();
}

void AutoJavaWizardPage::initializePage() {}

bool AutoJavaWizardPage::validatePage()
{
    auto s = APPLICATION->settings();

    // always store it, the user may come back to this page and change the answer
    const bool download = !ui->previousSettingsRadioButton->isChecked();
    if (download) {
        s->set("AutomaticJavaSwitch", true);
    }
    s->set("AutomaticJavaDownload", download);
    s->set("UserAskedAboutAutomaticJavaDownload", true);
    return true;
}

void AutoJavaWizardPage::retranslate()
{
    ui->retranslateUi(this);
}
