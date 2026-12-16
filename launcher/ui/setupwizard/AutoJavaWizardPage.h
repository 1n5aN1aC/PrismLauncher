#pragma once
#include <QWidget>
#include "BaseWizardPage.h"

namespace Ui {
class AutoJavaWizardPage;
}

class AutoJavaWizardPage : public BaseWizardPage {
    Q_OBJECT

   public:
    explicit AutoJavaWizardPage(QWidget* parent = nullptr);
    ~AutoJavaWizardPage();

    /// Whether the user still has to decide if the launcher may download Java
    static bool isRequired();

    void initializePage() override;
    bool validatePage() override;
    void retranslate() override;

   private:
    Ui::AutoJavaWizardPage* ui;
};
