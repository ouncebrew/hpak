#pragma once

#include <borealis.hpp>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include "view/storage_cell.hpp"

class StorageDataSource : public brls::RecyclerDataSource
{
  public:
    using SelectCallback = std::function<void(const StorageEntry& entry)>;
    void setItems(std::vector<StorageEntry> items, uint64_t totalBytes);
    void setOnSelect(SelectCallback cb) { onSelect = std::move(cb); }

    int numberOfSections(brls::RecyclerFrame* recycler) override;
    int numberOfRows(brls::RecyclerFrame* recycler, int section) override;
    brls::RecyclerCell* cellForRow(brls::RecyclerFrame* recycler, brls::IndexPath index) override;
    void didSelectRowAt(brls::RecyclerFrame* recycler, brls::IndexPath indexPath) override;
    float heightForRow(brls::RecyclerFrame* recycler, brls::IndexPath index) override;

  private:
    std::vector<StorageEntry> items;
    uint64_t totalBytes = 0;
    SelectCallback onSelect = nullptr;
};

class StorageTab : public brls::Box
{
  public:
    StorageTab();
    ~StorageTab() override;
    void willAppear(bool resetState) override;
    static brls::View* create();

  private:
    void computeUsage();
    void confirmClearCache(const StorageEntry& entry);

    BRLS_BIND(brls::RecyclerFrame, recycler, "recycler");
    BRLS_BIND(brls::Header, header, "header");

    StorageDataSource* dataSource = nullptr;
    std::shared_ptr<bool> alive = std::make_shared<bool>(true);
};
